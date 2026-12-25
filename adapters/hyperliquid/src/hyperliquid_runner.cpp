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
#include <type_traits>
#include <vector>

#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/decimal.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/hyperliquid_executor.h"
#include "quicktrade/venue/hyperliquid_session.h"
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

  std::vector<std::string> coins = parse_asset_list(rc_.asset);
  if (coins.empty()) coins.push_back("BTC");
  std::string coins_csv;
  for (std::size_t i = 0; i < coins.size(); ++i) {
    if (i > 0) coins_csv.push_back(',');
    coins_csv.append(coins[i]);
  }

  g_stop_requested.store(false, std::memory_order_release);
  std::signal(SIGINT, handle_signal);
  std::signal(SIGTERM, handle_signal);

  CurlHttpTransport http;
  TlsWsTransport ws;
  core::SystemClock clock;

  HyperliquidSessionConfig scfg;
  scfg.mainnet = rc_.mainnet;
  scfg.allow_mainnet = allow_mainnet;
  scfg.dry_run = rc_.dry_run;
  scfg.use_ws = rc_.use_ws;
  scfg.poll_ms = std::max(250, rc_.poll_ms);
  scfg.reconcile_ms = std::max(1000, rc_.reconcile_ms);
  scfg.reconcile_every = std::max(1, rc_.reconcile_every);
  scfg.max_polls = rc_.max_polls;
  scfg.account_address = env_or_empty("HYPERLIQUID_ACCOUNT_ADDRESS");
  scfg.vault_address = env_or_empty("HYPERLIQUID_VAULT_ADDRESS");
  scfg.assets = std::move(coins);
  scfg.strategy_name = rc_.strategy_name;
  scfg.params_path = rc_.params_path;
  scfg.journal_path = rc_.journal_path;

  std::cout << "--- hyperliquid session ---\n"
            << "network: " << (scfg.mainnet ? "MAINNET" : "TESTNET")
            << (scfg.dry_run ? " (DRY-RUN)" : " (LIVE)")
            << " | feed: " << (scfg.use_ws ? "WebSocket" : "REST") << "\n"
            << "signer: " << signer->address_hex() << "\n"
            << "assets: " << coins_csv << "\n";

  bool announced_live = false;
  HyperliquidSessionCallbacks cbs;
  cbs.on_telemetry = [&](const HyperliquidSessionSnapshot& s) {
    if (!announced_live && s.app_state == app::AppState::Live) {
      announced_live = true;
      std::cout << "state: LIVE | equity=$" << core::format_money_micro(s.equity_micro)
                << " | open_positions=" << s.open_positions.size() << "\n";
    }
  };

  HyperliquidSession session(cfg_, std::move(scfg), std::move(*signer), http,
                             rc_.use_ws ? &ws : nullptr, clock, std::move(cbs));
  const std::atomic<bool> no_manual_kill{false};
  const auto summary = session.run(g_stop_requested, no_manual_kill);

  if (!summary.ok) {
    std::cerr << "ERROR: " << summary.error << "\n";
    return 1;
  }

  std::cout << "--- hyperliquid session ended ---\n"
            << "strategy: " << summary.display_strategy_name
            << " | account: " << summary.user_address << "\n"
            << "ticks: " << summary.ticks_processed
            << " | orders_sent: " << summary.intents_sent
            << " | fills: " << summary.fills
            << " | stops_amended: " << summary.stops_amended
            << " | ws_reconnects: " << summary.ws_reconnects
            << " | final_state: " << app::to_string(summary.final_state)
            << " | equity=$" << core::format_money_micro(summary.final_equity_micro) << "\n";
  return summary.kill_switch_armed ? 1 : 0;
}

}  // namespace quicktrade::venue
