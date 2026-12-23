#pragma once

#include <string>

#include "propr/config/config.h"

namespace propr::venue {

// Live / dry-run session runner for Hyperliquid Perps.
// Wires CurlHttpTransport -> HyperliquidExecutor -> OrderManager -> RiskEngine -> Strategy
// with full Preflight, StateMachine (STARTING -> RECONCILING -> LIVE <-> BLIND -> FLATTENING -> HALTED),
// UTC midnight daily reset, and graceful SIGINT/SIGTERM shutdown.
class HyperliquidRunner {
 public:
  struct Config {
    bool mainnet{false};        // default: testnet
    bool allow_mainnet{false};  // requires explicit --i-understand-mainnet or PROPR_ALLOW_MAINNET=1
    bool dry_run{false};        // sign all orders locally, never POST /exchange
    int poll_ms{2000};          // REST allMids poll interval (clamped >= 250ms)
    int reconcile_every{5};     // sync clearinghouseState every N polls
    int max_polls{0};           // 0 = run until SIGINT/SIGTERM or kill-switch trip
    std::string asset{"BTC"};
    std::string strategy_name;
    std::string params_path;
    std::string journal_path;
  };

  HyperliquidRunner(config::RuntimeConfig cfg, Config rc);

  // Read-only connectivity smoke test (POST /info meta + allMids). No private key needed.
  static int run_info_check(bool mainnet = false);

  // Run live/dry-run session. Returns 0 on clean shutdown, non-zero on error or kill-switch trip.
  int run();

 private:
  config::RuntimeConfig cfg_;
  Config rc_;
};

}  // namespace propr::venue
