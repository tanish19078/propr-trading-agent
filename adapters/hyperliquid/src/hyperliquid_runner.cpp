#include "quicktrade/venue/hyperliquid_runner.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/preflight.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/event_bus.h"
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
#include "quicktrade/strategy/market_snapshot.h"
#include "quicktrade/strategy/strategy.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_ws_feed.h"
#include "quicktrade/venue/ws_client.h"

namespace quicktrade::venue {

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

int HyperliquidRunner::run_ws_check(bool mainnet, int seconds, std::string_view asset) {
  g_stop_requested.store(false, std::memory_order_release);
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  TlsWsTransport ws;
  core::EventBus bus;
  core::SystemClock clock;
  const auto coins = parse_asset_list(asset);
  HyperliquidWsConfig wcfg;
  wcfg.mainnet = mainnet;
  wcfg.asset_filters = coins;

  std::string coins_label = "ALL";
  if (!coins.empty()) {
    coins_label.clear();
    for (std::size_t i = 0; i < coins.size(); ++i) {
      if (i > 0) coins_label.push_back(',');
      coins_label.append(coins[i]);
    }
  }

  HyperliquidWsFeed feed(wcfg, ws, bus, clock);
  std::cout << "--- hyperliquid ws check ---\n"
            << "network: " << (mainnet ? "MAINNET" : "TESTNET") << "\n"
            << "endpoint: " << feed.url() << "\n"
            << "assets: " << coins_label
            << " | duration: " << std::max(1, seconds) << "s\n";

  feed.start();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, seconds));
  bool saw_connect = false;
  int ticks_seen = 0;

  while (!g_stop_requested.load(std::memory_order_acquire) &&
         std::chrono::steady_clock::now() < deadline) {
    bus.wait_and_drain(
        [&](core::Event& ev) {
          std::visit(
              [&](auto&& e) {
                using T = std::decay_t<decltype(e)>;
                if constexpr (std::is_same_v<T, schemas::v1::WsStatusV1>) {
                  if (e.connected) saw_connect = true;
                  std::cout << "  [ws] " << e.ws_name << " -> "
                            << (e.connected ? "CONNECTED" : "DISCONNECTED") << "\n";
                } else if constexpr (std::is_same_v<T, schemas::v1::TickV1>) {
                  ++ticks_seen;
                  if (ticks_seen <= 10) {
                    std::cout << "  [tick #" << ticks_seen << "] " << e.base << " mid=$"
                              << core::format_price_micro(e.mark_micro) << "\n";
                  }
                }
              },
              ev);
        },
        std::chrono::milliseconds(100));
  }

  feed.stop();
  std::cout << "summary: connected=" << (saw_connect ? "yes" : "no")
            << " | messages=" << feed.messages_received()
            << " | ticks=" << ticks_seen << "\n";
  return (saw_connect && feed.messages_received() > 0) ? 0 : 1;
}

int HyperliquidRunner::run_fetch_candles(bool mainnet,
                                         std::string_view assets_csv,
                                         std::string_view interval,
                                         int hours,
                                         const std::string& out_csv) {
  std::vector<std::string> coins = parse_asset_list(assets_csv);
  if (coins.empty()) coins.push_back("BTC");
  if (hours <= 0 || out_csv.empty()) {
    std::cerr << "ERROR: --hl-fetch-candles requires hours > 0 and non-empty output path\n";
    return 2;
  }

  CurlHttpTransport http;
  core::SystemClock clock;
  const std::int64_t end_ms = clock.now_ms();
  const std::int64_t start_ms = end_ms - static_cast<std::int64_t>(hours) * 3600LL * 1000LL;

  struct CsvRow {
    core::Nanos ts_ns{0};
    std::string coin;
    core::Price close_micro{0};
  };
  std::vector<CsvRow> rows;

  std::cout << "--- hyperliquid candle fetch ---\n"
            << "network: " << (mainnet ? "MAINNET" : "TESTNET")
            << " | interval: " << interval << " | lookback: " << hours << "h\n";

  for (const auto& coin : coins) {
    auto res = HyperliquidExecutor::fetch_candles(http, coin, interval, start_ms, end_ms, mainnet);
    if (!res.has_value()) {
      std::cerr << "ERROR: candleSnapshot failed for " << coin << ": " << res.error().message
                << "\n";
      return 1;
    }
    std::cout << "  " << std::left << std::setw(5) << coin << " candles=" << res->size();
    if (!res->empty()) {
      std::cout << "  first=$" << core::format_price_micro(res->front().close_micro)
                << "  last=$" << core::format_price_micro(res->back().close_micro);
    }
    std::cout << "\n";
    rows.reserve(rows.size() + res->size());
    for (const auto& c : *res) {
      rows.push_back({c.close_ms * 1'000'000LL, coin, c.close_micro});
    }
  }

  if (rows.empty()) {
    std::cerr << "ERROR: zero candles returned\n";
    return 1;
  }

  std::sort(rows.begin(), rows.end(), [](const CsvRow& a, const CsvRow& b) {
    if (a.ts_ns != b.ts_ns) return a.ts_ns < b.ts_ns;
    return a.coin < b.coin;
  });

  const auto parent = std::filesystem::path(out_csv).parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
  }
  std::ofstream out(out_csv, std::ios::binary);
  if (!out.is_open()) {
    std::cerr << "ERROR: failed to open output CSV: " << out_csv << "\n";
    return 1;
  }

  std::string buf;
  buf.reserve(std::min<std::size_t>(rows.size() * 32 + 32, 1 << 20));
  buf.append("ts_ns,base,mark_price\n");
  char num[32];
  for (const auto& r : rows) {
    auto [p1, e1] = std::to_chars(num, num + sizeof(num), r.ts_ns);
    (void)e1;
    buf.append(num, static_cast<std::size_t>(p1 - num));
    buf.push_back(',');
    buf.append(r.coin);
    buf.push_back(',');
    auto [p2, e2] = std::to_chars(num, num + sizeof(num), r.close_micro);
    (void)e2;
    buf.append(num, static_cast<std::size_t>(p2 - num));
    buf.push_back('\n');
    if (buf.size() >= (1 << 19)) {
      out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
      buf.clear();
    }
  }
  if (!buf.empty()) {
    out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
  }
  if (!out.good()) {
    std::cerr << "ERROR: failed while writing " << out_csv << "\n";
    return 1;
  }
  std::cout << "wrote " << rows.size() << " ticks -> " << out_csv << "\n";
  return 0;
}

int HyperliquidRunner::run() {
  const bool allow_mainnet = rc_.allow_mainnet || env_truthy("QUICKTRADE_ALLOW_MAINNET");
  if (rc_.mainnet && !allow_mainnet) {
    std::cerr << "ERROR: mainnet execution blocked. Pass BOTH --mainnet AND "
                 "--i-understand-mainnet (or set QUICKTRADE_ALLOW_MAINNET=1) to enable mainnet.\n";
    return 2;
  }

  const std::string priv_hex = env_or_empty("HYPERLIQUID_PRIVATE_KEY");
  if (priv_hex.empty()) {
    std::cerr << "ERROR: HYPERLIQUID_PRIVATE_KEY environment variable is required.\n"
                 "       Use --hl-info-check or --hl-ws-check for read-only checks without a key.\n";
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

  std::vector<std::string> coins = parse_asset_list(rc_.asset);
  if (coins.empty()) coins.push_back("BTC");

  std::string coins_csv;
  for (std::size_t i = 0; i < coins.size(); ++i) {
    if (i > 0) coins_csv.push_back(',');
    coins_csv.append(coins[i]);
  }

  std::unordered_map<std::string, std::unique_ptr<strategy::Strategy>> strategies;
  std::string display_strategy_name;
  for (const auto& coin : coins) {
    auto s = strategy::load_strategy(strat_name, params_path, coin);
    if (!s) {
      std::cerr << "ERROR: failed to load strategy '" << strat_name << "' for " << coin << "\n";
      return 2;
    }
    if (display_strategy_name.empty()) display_strategy_name = s->name();
    strategies.emplace(coin, std::move(s));
  }

  std::cout << "--- hyperliquid session ---\n"
            << "network: " << (exec.is_mainnet() ? "MAINNET" : "TESTNET")
            << (exec.is_dry_run() ? " (DRY-RUN)" : " (LIVE)")
            << " | feed: " << (rc_.use_ws ? "WebSocket" : "REST") << "\n"
            << "endpoint: " << exec.base_url() << "\n"
            << "signer: " << exec.signer_address() << "\n"
            << "account: " << exec.user_address() << "\n"
            << "strategy: " << display_strategy_name << " (" << coins_csv << ")\n";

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

  // 1. Initial REST reconciliation: universe meta, initial mids, clearinghouse state.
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

  // Startup WAL crash recovery & orphan-order reconciliation.
  const core::Nanos boot_ns = clock.now_ns();
  const auto wal_recovery = journal.reconstruct_state(boot_ns);
  if (wal_recovery.max_hwm_micro > 0) {
    account.raise_high_water_mark(wal_recovery.max_hwm_micro);
  }

  risk::TrailingStopTracker trail(risk::TrailingStopTracker::Config{
      .breakeven_trigger_r_bps = cfg_.limits.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.limits.trail_distance_r_bps,
      .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
      .min_amend_bps = 10,
  });
  if (auto blob = journal.get_strategy_state("trailing_stops"); blob.has_value()) {
    (void)trail.deserialize_json(*blob);
  }

  std::unordered_set<std::string> live_order_ids;
  std::unordered_map<std::string, HlOpenOrder> live_stops_by_coin;
  if (auto open_orders = exec.fetch_open_orders_detailed(); open_orders.has_value()) {
    for (const auto& o : *open_orders) {
      if (!o.cloid.empty()) live_order_ids.insert(o.cloid);
      if (o.reduce_only && o.is_trigger &&
          (o.order_type.find("Stop") != std::string::npos ||
           o.order_type.find("stop") != std::string::npos)) {
        live_stops_by_coin[o.coin] = o;
      }
    }
    if (init_state->open_positions == 0 && !open_orders->empty()) {
      QUICKTRADE_LOG_WARN("reconcile: {} orphan open order(s) found while account is flat",
                          open_orders->size());
      journal.write_event(
          boot_ns, "reconcile_divergence",
          R"({"field":"open_orders","orphan_count":)" + std::to_string(open_orders->size()) + "}");
      if (!rc_.dry_run) {
        const auto crep = exec.cancel_all();
        QUICKTRADE_LOG_INFO("reconcile: swept orphan open orders (status={} detail={})",
                            static_cast<int>(crep.status), crep.detail);
      }
    }
  } else {
    QUICKTRADE_LOG_WARN("initial frontendOpenOrders check failed: {}", open_orders.error().message);
  }

  std::vector<std::uint8_t> last_persisted_trail_blob;
  bool has_persisted_trail_blob = false;
  bool has_checkpoint = false;
  account::Account::Snapshot last_checkpoint_snap{};
  core::Nanos last_checkpoint_ns = 0;
  core::Nanos last_open_orders_sweep_ns = boot_ns;
  constexpr core::Nanos kCheckpointHeartbeatNs = 300LL * 1'000'000'000LL;
  constexpr core::Nanos kFlatOpenOrderSweepNs = 60LL * 1'000'000'000LL;

  auto maybe_write_checkpoint = [&](core::Nanos at_ns) {
    const auto as = account.snapshot();
    const bool changed = !has_checkpoint ||
                         as.balance != last_checkpoint_snap.balance ||
                         as.unrealized_pnl != last_checkpoint_snap.unrealized_pnl ||
                         as.isolated_margin != last_checkpoint_snap.isolated_margin ||
                         as.equity != last_checkpoint_snap.equity ||
                         as.high_water_mark != last_checkpoint_snap.high_water_mark;
    if (changed || (at_ns - last_checkpoint_ns) >= kCheckpointHeartbeatNs) {
      journal.write_snapshot({at_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                              as.equity, as.high_water_mark, "checkpoint"});
      last_checkpoint_snap = as;
      last_checkpoint_ns = at_ns;
      has_checkpoint = true;
    }
  };

  auto sync_trail_and_account_stops = [&](bool persist_blob) {
    const auto positions = account.open_positions();
    std::vector<std::string> open_names;
    open_names.reserve(positions.size());
    for (const auto& p : positions) {
      open_names.push_back(p.asset.base);
      std::optional<core::Price> venue_stop;
      std::optional<std::uint64_t> venue_oid;
      std::string venue_cloid;
      if (const auto sit = live_stops_by_coin.find(p.asset.base); sit != live_stops_by_coin.end()) {
        if (sit->second.trigger_px_micro > 0) venue_stop = sit->second.trigger_px_micro;
        if (sit->second.oid > 0) venue_oid = sit->second.oid;
        venue_cloid = sit->second.cloid;
      }
      trail.reconcile_position(p.asset.base, p.side, p.quantity, p.entry_price,
                               venue_stop, venue_oid, venue_cloid);
      if (const auto ts = trail.get(p.asset.base); ts.has_value() && ts->current_stop_micro > 0) {
        account.set_position_stop(p.asset.base, ts->current_stop_micro);
      }
    }
    trail.prune_except(open_names);
    if (persist_blob) {
      auto blob = trail.serialize_json();
      if (!has_persisted_trail_blob || blob != last_persisted_trail_blob) {
        journal.put_strategy_state("trailing_stops", blob, clock.now_ns());
        last_persisted_trail_blob = std::move(blob);
        has_persisted_trail_blob = true;
      }
    }
  };
  sync_trail_and_account_stops(/*persist_blob=*/false);

  bool dry_run_shadow_equity = false;
  if (account.equity() <= 0 && rc_.dry_run) {
    dry_run_shadow_equity = true;
    account.apply_account_update(cfg_.rules.initial_balance, 0, 0, 0, cfg_.rules.initial_balance);
    QUICKTRADE_LOG_WARN("dry_run wallet has $0 testnet equity; using shadow equity=${}",
                   core::format_money_micro(cfg_.rules.initial_balance));
  }

  const core::Money start_equity = account.equity();
  account::ChallengeRules rules;
  rules.initial_balance = start_equity > 0 ? start_equity : cfg_.rules.initial_balance;
  rules.profit_target_abs = cfg_.rules.profit_target;
  rules.max_overall_dd_abs = std::min(cfg_.rules.max_overall_dd, rules.initial_balance);
  rules.max_daily_loss_abs = std::min(cfg_.rules.max_daily_loss, rules.initial_balance);
  rules.drawdown_type = "static";

  core::Ulid ulid{static_cast<std::uint64_t>(boot_ns)};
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
      cfg_.hmac_secret.empty() ? ("hl-session-" + ulid.next()) : cfg_.hmac_secret;
  risk::RiskEngine engine(account, rules, sm, kill, rate, lev, sizing, ulid, clock, secret,
                          {.max_slippage_bps = cfg_.limits.slippage_buffer_bps,
                           .command_ttl_ms = 5000,
                           .round_trip_cost_bps = cfg_.limits.round_trip_cost_bps,
                           .max_open_positions = cfg_.limits.max_open_positions,
                           .max_portfolio_open_risk_bps = cfg_.limits.max_portfolio_open_risk_bps,
                           .loss_streak_trigger = cfg_.limits.loss_streak_trigger,
                           .loss_streak_cooldown_s = cfg_.limits.loss_streak_cooldown_s});

  // Preserve today's UTC daily-reset baseline and active loss-streak cooldown across restarts.
  if (wal_recovery.daily_reset_matches_utc_day(boot_ns) &&
      wal_recovery.last_daily_reset->equity > 0) {
    engine.set_daily_snapshot(wal_recovery.last_daily_reset->equity);
    QUICKTRADE_LOG_INFO("WAL recovery: restored today's daily_snapshot=${}, HWM=${}, loss_streak={}",
                        core::format_money_micro(wal_recovery.last_daily_reset->equity),
                        core::format_money_micro(account.high_water_mark()),
                        wal_recovery.consecutive_losses);
  } else {
    engine.set_daily_snapshot(account.equity());
    const auto s = account.snapshot();
    journal.write_snapshot({boot_ns, s.balance, s.unrealized_pnl, s.isolated_margin,
                            s.equity, s.high_water_mark, "daily_reset"});
  }
  engine.restore_loss_streak(wal_recovery.consecutive_losses, wal_recovery.last_loss_ns);

  exec::OrderManager order_manager(exec, journal, sm, clock, secret);
  const auto rec_sum = order_manager.reconcile_unresolved(live_order_ids);
  if (rec_sum.reconciled_live > 0 || rec_sum.abandoned > 0) {
    QUICKTRADE_LOG_INFO("WAL recovery: reconciled_live={}, abandoned_on_boot={}",
                        rec_sum.reconciled_live, rec_sum.abandoned);
  }

  // 2. Preflight green-check gates before entering LIVE.
  app::Preflight preflight;
  std::string missing_asset;
  preflight.add("assets_in_meta",
                [&] {
                  for (const auto& coin : coins) {
                    if (!exec.asset_meta(coin).has_value()) {
                      missing_asset = coin;
                      return false;
                    }
                  }
                  return true;
                },
                [&] { return "asset not listed in Hyperliquid meta: " + missing_asset; });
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

  // 3. Shared risk/strategy step helper used by both WS event-driven and REST modes.
  strategy::MarketSnapshot snap;
  core::Nanos last_good_tick_ns = clock.now_ns();
  core::Nanos next_day_ns = core::Clock::next_utc_midnight_ns(last_good_tick_ns);
  int ticks_processed = 0;
  int intents_sent = 0;
  int fills = 0;
  bool need_reconcile = false;

  auto check_kill_and_midnight = [&](core::Nanos now_ns) -> bool {
    const auto m = account.fast_metrics();
    snap.at_ns = now_ns;
    snap.equity = m.equity;
    snap.overall_headroom =
        std::max<core::Money>(m.equity - rules.dd_floor_from(m.high_water_mark), 0);
    snap.daily_headroom =
        std::max<core::Money>(m.equity - rules.daily_floor_from(engine.daily_snapshot()), 0);

    if (now_ns >= next_day_ns) {
      engine.set_daily_snapshot(m.equity);
      next_day_ns = core::Clock::next_utc_midnight_ns(now_ns);
      const auto as = account.snapshot();
      journal.write_snapshot({now_ns, as.balance, as.unrealized_pnl, as.isolated_margin,
                              as.equity, as.high_water_mark, "daily_reset"});
      journal.write_event(now_ns, "daily_reset",
                          R"({"equity_micro":)" + std::to_string(m.equity) + "}");
    }

    auto trip = kill.check_floating_values(m.equity, m.high_water_mark, rules);
    if (!trip) trip = kill.check_daily_values(m.equity, rules, engine.daily_snapshot());
    if (trip) {
      QUICKTRADE_LOG_ERROR("KILL SWITCH TRIPPED ({}) -> FLATTENING", trip->detail);
      journal.write_event(trip->at_ns, "kill_switch_trip",
                          R"({"detail":")" + trip->detail + R"("})");
      sm.transition(app::AppState::Flattening);
      order_manager.flatten_all(account);
      sm.transition(app::AppState::Halted);
      return true;
    }
    return false;
  };

  int stops_amended = 0;

  auto on_price_tick = [&](const std::string& coin, core::Price mid_micro,
                           core::Nanos now_ns) -> bool {
    auto& st = snap.asset(coin);
    st.push(mid_micro, now_ns);
    st.bid = mid_micro;
    st.ask = mid_micro;
    ++ticks_processed;

    if (check_kill_and_midnight(now_ns)) return true;

    // Live monotonic breakeven promotion & trailing-stop on-exchange amendment.
    if (sm.allows_new_entries()) {
      if (const auto new_stop = trail.evaluate_mark(coin, mid_micro); new_stop.has_value()) {
        if (const auto ts = trail.get(coin); ts.has_value()) {
          auto amend_res = exec.amend_stop_loss(
              coin, ts->side, ts->quantity_nano, *new_stop,
              ts->sl_oid > 0 ? std::optional<std::uint64_t>{ts->sl_oid} : std::nullopt,
              ts->sl_cloid);
          if (amend_res.has_value()) {
            ++stops_amended;
            trail.confirm_stop_amended(coin, *new_stop, *amend_res);
            account.set_position_stop(coin, *new_stop);
            journal.put_strategy_state("trailing_stops", trail.serialize_json(), now_ns);
            journal.write_event(
                now_ns, "stop_amended",
                R"({"asset_base":")" + coin + R"(","new_stop_micro":)" +
                    std::to_string(*new_stop) + R"(,"oid":)" + std::to_string(*amend_res) + "}");
            QUICKTRADE_LOG_INFO("hyperliquid stop amended {} -> ${} (oid={})",
                                coin, core::format_price_micro(*new_stop), *amend_res);
          } else {
            QUICKTRADE_LOG_WARN("hyperliquid stop amend failed for {}: {}",
                                coin, amend_res.error().message);
          }
        }
      }
    }

    const auto sit = strategies.find(coin);
    if (sit != strategies.end() && sm.allows_new_entries() && !account.has_open_position(coin)) {
      if (auto intent = sit->second->on_market(snap)) {
        if (intent->intent_uuid.empty()) intent->intent_uuid = ulid.next();
        auto decision = engine.evaluate(*intent);
        if (decision.outcome != schemas::v1::RiskOutcomeV1::Reject &&
            decision.command.has_value()) {
          ++intents_sent;
          const auto& cmd = *decision.command;
          const auto rep = order_manager.execute(cmd);
          QUICKTRADE_LOG_INFO("hyperliquid exec coin={} status={} filled={} avg_px={} detail={}",
                         coin,
                         static_cast<int>(rep.status),
                         core::format_qty_nano(rep.filled_quantity_nano),
                         core::format_price_micro(rep.average_fill_price_micro),
                         rep.detail);
          if (rep.status == schemas::v1::ExecutionStatusV1::Filled ||
              rep.status == schemas::v1::ExecutionStatusV1::PartiallyFilled) {
            ++fills;
            const auto pos_side = (cmd.position_side == "short") ? core::PositionSide::Short
                                                                 : core::PositionSide::Long;
            const core::Price entry_px = rep.average_fill_price_micro > 0
                                             ? rep.average_fill_price_micro
                                             : mid_micro;
            const std::string sl_cloid =
                (cmd.stop_intent_id.has_value() && !cmd.stop_intent_id->empty())
                    ? cloid_from_id(*cmd.stop_intent_id)
                    : std::string{};
            trail.register_position(coin, pos_side, rep.filled_quantity_nano, entry_px,
                                    cmd.stop_trigger_price_micro.value_or(0), 0, sl_cloid);
            if (cmd.stop_trigger_price_micro.has_value()) {
              account.set_position_stop(coin, *cmd.stop_trigger_price_micro);
            }
            journal.put_strategy_state("trailing_stops", trail.serialize_json(), now_ns);
            need_reconcile = true;
          }
        }
      }
    }
    return false;
  };

  std::uint64_t ws_reconnects = 0;

  if (rc_.use_ws) {
    // Event-driven WebSocket loop (sub-millisecond wakeup via EventBus::wait_and_drain).
    TlsWsTransport ws;
    core::EventBus bus;
    HyperliquidWsConfig wcfg;
    wcfg.mainnet = rc_.mainnet;
    wcfg.asset_filters = coins;
    wcfg.user_address = exec.user_address();

    HyperliquidWsFeed feed(wcfg, ws, bus, clock);
    feed.start();

    bool ws_connected = false;
    int consecutive_clean_reconciles = 0;
    const core::Nanos reconcile_ns =
        static_cast<core::Nanos>(std::max(1000, rc_.reconcile_ms)) * 1'000'000LL;
    core::Nanos last_reconcile_ns = clock.now_ns();
    bool halted = false;

    while (!halted && !g_stop_requested.load(std::memory_order_acquire) &&
           (rc_.max_polls <= 0 || ticks_processed < rc_.max_polls)) {
      bus.wait_and_drain(
          [&](core::Event& ev) {
            if (halted || (rc_.max_polls > 0 && ticks_processed >= rc_.max_polls)) return;
            std::visit(
                [&](auto&& e) {
                  using T = std::decay_t<decltype(e)>;
                  if constexpr (std::is_same_v<T, schemas::v1::WsStatusV1>) {
                    ws_connected = e.connected;
                    if (!e.connected) {
                      consecutive_clean_reconciles = 0;
                      if (sm.state() == app::AppState::Live) {
                        QUICKTRADE_LOG_ERROR("hyperliquid_ws dropped -> entering BLIND state");
                        sm.transition(app::AppState::Blind);
                      }
                    } else {
                      last_good_tick_ns = clock.now_ns();
                      need_reconcile = true;
                    }
                  } else if constexpr (std::is_same_v<T, schemas::v1::FillV1>) {
                    QUICKTRADE_LOG_INFO("hyperliquid_ws fill {} {} qty={} px={} fee={}",
                                   e.side, e.asset_base,
                                   core::format_qty_nano(e.quantity_nano),
                                   core::format_price_micro(e.price_micro),
                                   core::format_money_micro(e.fee_micro));
                    if (const auto sit = strategies.find(e.asset_base); sit != strategies.end()) {
                      sit->second->on_fill(e);
                    }
                    need_reconcile = true;
                  } else if constexpr (std::is_same_v<T, schemas::v1::OrderUpdateV1>) {
                    QUICKTRADE_LOG_INFO("hyperliquid_ws order_update {} {} oid={} status={}",
                                        e.asset_base, e.side, e.oid, e.status);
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
                    }
                  } else if constexpr (std::is_same_v<T, schemas::v1::TickV1>) {
                    exec.update_mid(e.base, e.mark_micro, e.at_ns);
                    if (strategies.find(e.base) != strategies.end()) {
                      last_good_tick_ns = e.at_ns;
                      if (on_price_tick(e.base, e.mark_micro, e.at_ns)) {
                        halted = true;
                      }
                    }
                  }
                },
                ev);
          },
          std::chrono::milliseconds(100));

      if (halted) break;

      const core::Nanos now_ns = clock.now_ns();
      const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
      if (silence_ms >= cfg_.limits.ws_blind_mode_after_ms &&
          sm.state() == app::AppState::Live) {
        QUICKTRADE_LOG_ERROR("WS feed silent for {} ms -> entering BLIND state", silence_ms);
        consecutive_clean_reconciles = 0;
        sm.transition(app::AppState::Blind);
      }

      const core::Nanos due_ns =
          (sm.state() == app::AppState::Blind) ? std::min<core::Nanos>(reconcile_ns, 2'000'000'000LL)
                                               : reconcile_ns;
      if (!dry_run_shadow_equity &&
          (need_reconcile || (now_ns - last_reconcile_ns) >= due_ns)) {
        const bool event_triggered = need_reconcile;
        need_reconcile = false;
        last_reconcile_ns = now_ns;
        auto ch = exec.fetch_clearinghouse_state(account);
        if (ch.has_value()) {
          const bool need_open_orders =
              ch->open_positions > 0 || !trail.empty() || event_triggered ||
              sm.state() == app::AppState::Blind ||
              (now_ns - last_open_orders_sweep_ns) >= kFlatOpenOrderSweepNs;
          if (need_open_orders) {
            last_open_orders_sweep_ns = now_ns;
            if (auto open_det = exec.fetch_open_orders_detailed(); open_det.has_value()) {
              live_stops_by_coin.clear();
              for (const auto& o : *open_det) {
                if (o.reduce_only && o.is_trigger &&
                    (o.order_type.find("Stop") != std::string::npos ||
                     o.order_type.find("stop") != std::string::npos)) {
                  live_stops_by_coin[o.coin] = o;
                }
              }
            }
          } else {
            live_stops_by_coin.clear();
          }
          sync_trail_and_account_stops(/*persist_blob=*/true);
          maybe_write_checkpoint(now_ns);
          ++consecutive_clean_reconciles;
          const core::Nanos cur_silence_ms = (clock.now_ns() - last_good_tick_ns) / 1'000'000LL;
          if (ws_connected && cur_silence_ms < cfg_.limits.ws_blind_mode_after_ms &&
              sm.state() == app::AppState::Blind && consecutive_clean_reconciles >= 2) {
            QUICKTRADE_LOG_INFO("WS up + {} clean reconciles -> recovering BLIND -> LIVE",
                           consecutive_clean_reconciles);
            sm.transition(app::AppState::Live);
          }
          if (check_kill_and_midnight(now_ns)) {
            halted = true;
          }
        } else {
          consecutive_clean_reconciles = 0;
          QUICKTRADE_LOG_WARN("clearinghouse reconcile failed: {}", ch.error().message);
        }
      }
    }

    feed.stop();
    ws_reconnects = feed.reconnects();
  } else {
    // REST polling fallback loop (--rest-only).
    const int poll_ms = std::max(250, rc_.poll_ms);
    const int reconcile_every = std::max(1, rc_.reconcile_every);
    int consecutive_clean_reconciles = 0;
    int polls = 0;

    while (!g_stop_requested.load(std::memory_order_acquire) &&
           (rc_.max_polls <= 0 || polls < rc_.max_polls)) {
      ++polls;
      const core::Nanos now_ns = clock.now_ns();

      auto mids = exec.fetch_all_mids();
      if (!mids.has_value()) {
        QUICKTRADE_LOG_WARN("hyperliquid allMids poll {} failed: {}", polls, mids.error().message);
        consecutive_clean_reconciles = 0;
        const core::Nanos silence_ms = (now_ns - last_good_tick_ns) / 1'000'000LL;
        if (silence_ms >= cfg_.limits.ws_blind_mode_after_ms &&
            sm.state() == app::AppState::Live) {
          QUICKTRADE_LOG_ERROR("feed silent for {} ms -> entering BLIND state", silence_ms);
          sm.transition(app::AppState::Blind);
        }
        sleep_interruptible_ms(poll_ms);
        continue;
      }

      last_good_tick_ns = now_ns;
      if (!dry_run_shadow_equity &&
          (need_reconcile || polls % reconcile_every == 0 || sm.state() == app::AppState::Blind)) {
        const bool event_triggered = need_reconcile;
        need_reconcile = false;
        auto ch = exec.fetch_clearinghouse_state(account);
        if (ch.has_value()) {
          const bool need_open_orders =
              ch->open_positions > 0 || !trail.empty() || event_triggered ||
              sm.state() == app::AppState::Blind ||
              (now_ns - last_open_orders_sweep_ns) >= kFlatOpenOrderSweepNs;
          if (need_open_orders) {
            last_open_orders_sweep_ns = now_ns;
            if (auto open_det = exec.fetch_open_orders_detailed(); open_det.has_value()) {
              live_stops_by_coin.clear();
              for (const auto& o : *open_det) {
                if (o.reduce_only && o.is_trigger &&
                    (o.order_type.find("Stop") != std::string::npos ||
                     o.order_type.find("stop") != std::string::npos)) {
                  live_stops_by_coin[o.coin] = o;
                }
              }
            }
          } else {
            live_stops_by_coin.clear();
          }
          sync_trail_and_account_stops(/*persist_blob=*/true);
          maybe_write_checkpoint(now_ns);
          ++consecutive_clean_reconciles;
          if (sm.state() == app::AppState::Blind && consecutive_clean_reconciles >= 2) {
            QUICKTRADE_LOG_INFO("reconcile clean ({}x) -> recovering BLIND -> LIVE",
                           consecutive_clean_reconciles);
            sm.transition(app::AppState::Live);
          }
        } else {
          consecutive_clean_reconciles = 0;
          QUICKTRADE_LOG_WARN("clearinghouse reconcile failed: {}", ch.error().message);
        }
      }

      bool halted_poll = false;
      for (const auto& coin : coins) {
        if (const auto pit = mids->find(coin); pit != mids->end()) {
          if (on_price_tick(coin, pit->second, now_ns)) {
            halted_poll = true;
            break;
          }
        }
      }
      if (halted_poll) break;

      sleep_interruptible_ms(poll_ms);
    }
  }

  for (auto& [_, strat] : strategies) {
    strat->on_shutdown();
  }
  {
    const auto as = account.snapshot();
    journal.write_snapshot({clock.now_ns(), as.balance, as.unrealized_pnl, as.isolated_margin,
                            as.equity, as.high_water_mark, "checkpoint"});
    journal.put_strategy_state("trailing_stops", trail.serialize_json(), clock.now_ns());
  }
  std::cout << "--- hyperliquid session ended ---\n"
            << "ticks: " << ticks_processed << " | orders_sent: " << intents_sent
            << " | fills: " << fills
            << " | stops_amended: " << stops_amended
            << " | ws_reconnects: " << ws_reconnects
            << " | final_state: " << app::to_string(sm.state())
            << " | equity=$" << core::format_money_micro(account.equity()) << "\n";
  return kill.armed() ? 1 : 0;
}

}  // namespace quicktrade::venue
