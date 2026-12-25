#pragma once

#include <string>
#include <string_view>

#include "quicktrade/config/config.h"

namespace quicktrade::venue {

// Live / dry-run session runner for Hyperliquid Perps.
// Default mode streams real-time allMids + userFills over HyperliquidWsFeed into
// core::EventBus::wait_and_drain(), with periodic REST clearinghouse reconciliation
// and --rest-only polling fallback.
class HyperliquidRunner {
 public:
  struct Config {
    bool mainnet{false};        // default: testnet
    bool allow_mainnet{false};  // requires explicit --i-understand-mainnet or QUICKTRADE_ALLOW_MAINNET=1
    bool dry_run{false};        // sign all orders locally, never POST /exchange
    bool use_ws{true};          // true = real-time WebSocket stream, false = REST polling fallback
    int poll_ms{2000};          // REST poll interval (used when use_ws == false; clamped >= 250ms)
    int reconcile_ms{10000};    // periodic clearinghouseState reconcile interval in WS mode
    int reconcile_every{5};     // sync clearinghouseState every N polls in REST mode
    int max_polls{0};           // 0 = run until SIGINT/SIGTERM or kill-switch trip
    std::string asset{"BTC"};
    std::string strategy_name;
    std::string params_path;
    std::string journal_path;
  };

  HyperliquidRunner(config::RuntimeConfig cfg, Config rc);

  // Read-only REST connectivity smoke test (POST /info meta + allMids). No private key needed.
  static int run_info_check(bool mainnet = false);

  // Read-only WebSocket streaming smoke test (wss://.../ws allMids). No private key needed.
  static int run_ws_check(bool mainnet = false, int seconds = 6, std::string_view asset = "BTC");

  // Read-only historical candle fetcher (POST /info candleSnapshot) writing a sorted
  // single- or multi-asset CSV (`ts_ns,base,mark_price`) directly usable by quicktrade_backtest.
  static int run_fetch_candles(bool mainnet,
                               std::string_view assets_csv,
                               std::string_view interval,
                               int hours,
                               const std::string& out_csv);

  // Run live/dry-run session. Returns 0 on clean shutdown, non-zero on error or kill-switch trip.
  int run();

 private:
  config::RuntimeConfig cfg_;
  Config rc_;
};

}  // namespace quicktrade::venue
