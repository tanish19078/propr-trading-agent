#include <chrono>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <string>

#include "quicktrade/app/sim_runner.h"
#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/log/logger.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/risk/trailing_stop.h"
#include "quicktrade/schemas/sign.h"
#include "quicktrade/strategy/market_snapshot.h"
#ifdef QUICKTRADE_HAS_HYPERLIQUID
#include "quicktrade/venue/hyperliquid_runner.h"
#endif
#ifdef QUICKTRADE_HAS_CONTROL
#include "quicktrade/control/control_runner.h"
#endif

namespace {

void usage() {
  std::cout <<
      "usage: quicktrade_agent [--config PATH] [--sim | --bench | --serve | --live-hl | --hl-info-check | --hl-ws-check]\n"
      "                   [--ticks N] [--seed S] [--strategy NAME] [--params PATH]\n"
      "                   [--journal PATH] [--gen-sample TICKS OUT.csv]\n"
      "                   [--port N] [--bind IP] [--dry-run] [--rest-only]\n"
      "                   [--mainnet --i-understand-mainnet] [--poll-ms N] [--max-polls N]\n"
      "                   [--ws-seconds N] [--asset COIN]\n"
      "\n"
      "  --config PATH            YAML config file (default: config/runtime.yaml)\n"
      "  --sim                    Run offline simulator session (default mode)\n"
      "  --bench                  Run hot-path microbenchmarks + 100k-tick throughput\n"
      "  --serve                  Start local one-click web dashboard & JSON control plane\n"
      "  --port N                 Control plane HTTP port for --serve (default: 8080)\n"
      "  --bind IP                Bind address for --serve (default: 127.0.0.1)\n"
      "  --ticks N                Synthetic ticks (default: 2000; 30s logical step)\n"
      "  --seed S                 Seed for synthetic market & simulator RNG\n"
      "  --strategy NAME          Built-in strategy (adaptive, range_mr, momentum, donchian, ma_cross)\n"
      "  --params PATH            Strategy YAML params override\n"
      "  --journal PATH           SQLite journal path (default: :memory:)\n"
      "  --journal-report PATH    Inspect SQLite WAL journal recovery state & trade audit JSON\n"
      "  --gen-sample TICKS PATH  Generate deterministic synthetic CSV data\n"
      "  --hl-info-check          Read-only Hyperliquid REST /info smoke test (no key required)\n"
      "  --hl-ws-check            Read-only Hyperliquid WebSocket allMids smoke test (no key required)\n"
      "  --hl-fetch-candles COINS INTERVAL HOURS OUT.csv\n"
      "                           Fetch real historical OHLCV candles to backtest CSV (no key required)\n"
      "  --ws-seconds N           Duration in seconds for --hl-ws-check (default: 6)\n"
      "  --live-hl                Run live Hyperliquid Perps session (default: testnet + WebSocket)\n"
      "  --rest-only              Use REST polling instead of WebSocket in --live-hl mode\n"
      "  --dry-run                Sign Hyperliquid actions locally without POST /exchange\n"
      "  --mainnet                Target Hyperliquid mainnet (requires --i-understand-mainnet)\n"
      "  --i-understand-mainnet   Explicit safety opt-in required alongside --mainnet\n"
      "  --poll-ms N              REST poll interval in ms for --rest-only (default: 2000)\n"
      "  --max-polls N            Stop after N ticks/polls (default: 0 = unlimited)\n"
      "  --asset/--assets COINS   Comma-separated perp symbols (default: BTC; e.g. BTC,ETH,SOL)\n";
}

int run_benchmarks(const quicktrade::config::RuntimeConfig& cfg) {
  using Clock = std::chrono::steady_clock;
  std::cout << std::fixed << std::setprecision(1);

  // 1. PriceRing push + O(1) prefix-sum SMA/ATR/ER
  {
    constexpr int N = 1'000'000;
    quicktrade::strategy::PriceRing ring(500);
    volatile std::int64_t sink = 0;
    const auto t0 = Clock::now();
    for (int i = 0; i < N; ++i) {
      ring.push(60'000'000'000LL + (i & 1023) * 1000LL);
      if (i >= 201) {
        sink += ring.sum_last(50) + ring.sum_last(200) + ring.abs_diff_sum_last(100);
      }
    }
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    (void)sink;
    std::cout << "PriceRing push+SMA50+SMA200+ATR100 : " << (ns / N) << " ns/tick\n";
  }

  // 2. ULID batch + canonical HMAC sign + verify
  {
    constexpr int N = 50'000;
    quicktrade::core::Ulid ulid{42};
    quicktrade::schemas::v1::OrderCommandV1 cmd;
    cmd.asset_base = "BTC";
    cmd.entry_side = "buy";
    cmd.position_side = "long";
    cmd.quantity_nano = 1'000'000;
    cmd.entry_limit_price_micro = 60'000'000'000LL;
    cmd.stop_trigger_price_micro = 59'500'000'000LL;
    cmd.tp_price_micro = 61'000'000'000LL;
    int verified = 0;
    std::string ids[5];
    const auto t0 = Clock::now();
    for (int i = 0; i < N; ++i) {
      ulid.next_batch(ids, 5);
      cmd.command_uuid.assign(ids[0]);
      cmd.order_group_id.assign(ids[1]);
      cmd.entry_intent_id.assign(ids[2]);
      cmd.stop_intent_id = ids[3];
      cmd.tp_intent_id = ids[4];
      quicktrade::schemas::sign_in_place(cmd, "bench-secret");
      verified += quicktrade::schemas::verify(cmd, "bench-secret") ? 1 : 0;
    }
    const double ns = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
    std::cout << "ULID(x5) + HMAC sign + verify      : " << (ns / N)
              << " ns/order (ok=" << verified << ")\n";
  }

  // 3. Full end-to-end 100k-tick pipeline per strategy (RiskEngine + HMAC + SQLite + Sim)
  auto ticks = quicktrade::app::SimRunner::make_synthetic_ticks(100'000, 7);
  for (const auto& s : cfg.strategies) {
    const auto t0 = Clock::now();
    quicktrade::app::SimRunner runner(
        cfg, {.strategy_name = s.name,
              .params_path = s.params_path,
              .journal_path = ":memory:",
              .close_at_end = true});
    const auto sum = runner.run_ticks(ticks);
    const double ms =
        static_cast<double>(
            std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count()) /
        1000.0;
    const double tps = (100'000.0 / ms) * 1000.0;
    std::cout << "100k ticks [" << std::left << std::setw(17) << s.name << "] : "
              << std::right << std::setw(6) << ms << " ms  ("
              << std::setw(9) << (tps / 1e6) << " M ticks/s, "
              << (ms * 1e6 / 100'000.0) << " ns/tick, trades=" << sum.intents_approved
              << ")\n";
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  std::string config_path = "config/runtime.yaml";
  std::string strategy_override, params_override;
  std::string journal_path;
  std::string journal_report_path;
  bool bench = false;
  bool serve = false;
  bool live_hl = false;
  bool hl_info_check = false;
  bool hl_ws_check = false;
  bool dry_run = false;
  bool rest_only = false;
  bool mainnet = false;
  bool allow_mainnet = false;
  std::string bind_addr = "127.0.0.1";
  std::uint16_t port = 8080;
  int poll_ms = 2000;
  int max_polls = 0;
  int ws_seconds = 6;
  std::string asset = "BTC";
  int sim_ticks = 2000;
  std::uint64_t sim_seed = 42;
  long long gen_ticks = 0;
  std::string gen_out;
  bool hl_fetch_candles = false;
  std::string fetch_coins, fetch_interval, fetch_out;
  int fetch_hours = 0;

  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "--config" && i + 1 < argc) {
      config_path = argv[++i];
    } else if (a == "--sim") {
      // default offline mode
    } else if (a == "--bench") {
      bench = true;
    } else if (a == "--serve") {
      serve = true;
    } else if (a == "--port" && i + 1 < argc) {
      port = static_cast<std::uint16_t>(std::stoul(argv[++i]));
    } else if (a == "--bind" && i + 1 < argc) {
      bind_addr = argv[++i];
    } else if (a == "--live-hl") {
      live_hl = true;
    } else if (a == "--hl-info-check") {
      hl_info_check = true;
    } else if (a == "--hl-ws-check") {
      hl_ws_check = true;
    } else if (a == "--ws-seconds" && i + 1 < argc) {
      ws_seconds = std::stoi(argv[++i]);
    } else if (a == "--rest-only") {
      rest_only = true;
    } else if (a == "--dry-run") {
      dry_run = true;
    } else if (a == "--mainnet") {
      mainnet = true;
    } else if (a == "--i-understand-mainnet") {
      allow_mainnet = true;
    } else if (a == "--poll-ms" && i + 1 < argc) {
      poll_ms = std::stoi(argv[++i]);
    } else if (a == "--max-polls" && i + 1 < argc) {
      max_polls = std::stoi(argv[++i]);
    } else if ((a == "--asset" || a == "--assets") && i + 1 < argc) {
      asset = argv[++i];
    } else if (a == "--ticks" && i + 1 < argc) {
      sim_ticks = std::stoi(argv[++i]);
    } else if (a == "--seed" && i + 1 < argc) {
      sim_seed = std::stoull(argv[++i]);
    } else if (a == "--strategy" && i + 1 < argc) {
      strategy_override = argv[++i];
    } else if (a == "--params" && i + 1 < argc) {
      params_override = argv[++i];
    } else if (a == "--journal" && i + 1 < argc) {
      journal_path = argv[++i];
    } else if (a == "--journal-report" && i + 1 < argc) {
      journal_report_path = argv[++i];
    } else if (a == "--gen-sample" && i + 2 < argc) {
      gen_ticks = std::stoll(argv[++i]);
      gen_out = argv[++i];
    } else if (a == "--hl-fetch-candles" && i + 4 < argc) {
      hl_fetch_candles = true;
      fetch_coins = argv[++i];
      fetch_interval = argv[++i];
      fetch_hours = std::stoi(argv[++i]);
      fetch_out = argv[++i];
    } else if (a == "--help" || a == "-h") {
      usage();
      return 0;
    }
  }

  if (!journal_report_path.empty()) {
    try {
      quicktrade::core::SystemClock wall;
      const auto now_ns = wall.now_ns();
      quicktrade::persist::Journal journal(journal_report_path);
      const auto rec = journal.reconstruct_state(now_ns);
      quicktrade::risk::TrailingStopTracker trail;
      if (auto blob = journal.get_strategy_state("trailing_stops"); blob.has_value()) {
        (void)trail.deserialize_json(*blob);
      }
      nlohmann::json tracked = nlohmann::json::array();
      for (const auto& [_, st] : trail.all()) {
        tracked.push_back({
            {"asset", st.asset_base},
            {"side", st.side == quicktrade::core::PositionSide::Long ? "long" : "short"},
            {"qty", quicktrade::core::format_qty_nano(st.quantity_nano)},
            {"entry_usd", quicktrade::core::format_price_micro(st.entry_price_micro)},
            {"stop_usd", quicktrade::core::format_price_micro(st.current_stop_micro)},
            {"best_mark_usd", quicktrade::core::format_price_micro(st.best_mark_micro)},
            {"breakeven_armed", st.breakeven_armed},
            {"sl_oid", st.sl_oid},
        });
      }
      nlohmann::json out = {
          {"journal_path", journal_report_path},
          {"max_hwm_usd", quicktrade::core::format_money_micro(rec.max_hwm_micro)},
          {"daily_reset_today", rec.daily_reset_matches_utc_day(now_ns)},
          {"last_daily_reset_usd",
           rec.last_daily_reset.has_value()
               ? quicktrade::core::format_money_micro(rec.last_daily_reset->equity)
               : "none"},
          {"unresolved_intents", rec.unresolved_intents.size()},
          {"total_trades", rec.total_trades},
          {"wins", rec.wins},
          {"losses", rec.losses},
          {"consecutive_losses", rec.consecutive_losses},
          {"realized_pnl_usd", quicktrade::core::format_money_micro(rec.total_realized_pnl_micro)},
          {"fees_usd", quicktrade::core::format_money_micro(rec.total_fees_micro)},
          {"kill_switch_trips", rec.kill_switch_trips},
          {"reconcile_divergences", rec.reconcile_divergences},
          {"tracked_trailing_stops", std::move(tracked)},
      };
      std::cout << out.dump(2) << "\n";
      return 0;
    } catch (const std::exception& e) {
      std::cerr << "journal report failed: " << e.what() << "\n";
      return 1;
    }
  }

  if (hl_info_check) {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    return quicktrade::venue::HyperliquidRunner::run_info_check(mainnet);
#else
    std::cerr << "Hyperliquid support was not compiled in (requires libcurl + OpenSSL).\n";
    return 2;
#endif
  }

  if (hl_ws_check) {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    return quicktrade::venue::HyperliquidRunner::run_ws_check(mainnet, ws_seconds, asset);
#else
    std::cerr << "Hyperliquid support was not compiled in (requires libcurl + OpenSSL).\n";
    return 2;
#endif
  }

  if (hl_fetch_candles) {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    return quicktrade::venue::HyperliquidRunner::run_fetch_candles(
        mainnet, fetch_coins, fetch_interval, fetch_hours, fetch_out);
#else
    std::cerr << "Hyperliquid support was not compiled in (requires libcurl + OpenSSL).\n";
    return 2;
#endif
  }

  if (gen_ticks > 0) {
    if (!quicktrade::app::SimRunner::write_sample_csv(gen_ticks, sim_seed, gen_out)) {
      std::cerr << "failed to write sample CSV: " << gen_out << "\n";
      return 1;
    }
    std::cout << "wrote " << gen_ticks << " ticks -> " << gen_out << "\n";
    return 0;
  }

  quicktrade::config::RuntimeConfig cfg;
  try {
    cfg = quicktrade::config::load(config_path);
  } catch (const std::exception& e) {
    std::cerr << "config error: " << e.what() << "\n";
    return 2;
  }

  quicktrade::log::init(cfg.paths.log_path);
  if (bench) return run_benchmarks(cfg);

  if (serve) {
#ifdef QUICKTRADE_HAS_CONTROL
    quicktrade::control::ControlRunner::Config cc{
        .bind_addr = bind_addr,
        .port = port,
        .allow_mainnet = mainnet && allow_mainnet,
    };
    quicktrade::control::ControlRunner runner(std::move(cfg), std::move(cc));
    return runner.run();
#else
    std::cerr << "Control server support was not compiled in (QUICKTRADE_ENABLE_CONTROL=OFF).\n";
    return 2;
#endif
  }

  if (live_hl) {
#ifdef QUICKTRADE_HAS_HYPERLIQUID
    quicktrade::venue::HyperliquidRunner::Config hrc{
        .mainnet = mainnet,
        .allow_mainnet = allow_mainnet,
        .dry_run = dry_run,
        .use_ws = !rest_only,
        .poll_ms = poll_ms,
        .max_polls = max_polls,
        .asset = asset,
        .strategy_name = strategy_override,
        .params_path = params_override,
        .journal_path = journal_path,
    };
    quicktrade::venue::HyperliquidRunner runner(std::move(cfg), std::move(hrc));
    return runner.run();
#else
    std::cerr << "Hyperliquid support was not compiled in (requires libcurl + OpenSSL).\n";
    return 2;
#endif
  }

  quicktrade::app::SimRunner::Config rc{
      .ticks = sim_ticks,
      .seed = sim_seed,
      .strategy_name = strategy_override,
      .params_path = params_override,
      .journal_path = journal_path.empty() ? ":memory:" : journal_path,
      .assets = quicktrade::app::SimRunner::parse_asset_list(asset),
  };
  quicktrade::app::SimRunner runner(std::move(cfg), std::move(rc));
  return runner.run();
}
