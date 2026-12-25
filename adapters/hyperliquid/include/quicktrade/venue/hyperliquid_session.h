#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/account/position.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/config/config.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/types.h"
#include "quicktrade/strategy/strategy.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"
#include "quicktrade/venue/ws_client.h"

namespace quicktrade::venue {

struct HyperliquidSessionConfig {
  bool mainnet{false};
  bool allow_mainnet{false};
  bool dry_run{false};
  bool use_ws{true};
  int poll_ms{2000};
  int reconcile_ms{10000};
  int reconcile_every{5};
  int max_polls{0};
  int ws_wait_slice_ms{100};
  int ws_poll_slice_ms{100};
  int ws_reconnect_min_ms{500};
  int ws_reconnect_max_ms{8000};
  std::string account_address;
  std::string vault_address;
  std::vector<std::string> assets;
  std::string strategy_name{"adaptive"};
  std::string params_path;
  std::string journal_path;
};

struct HyperliquidSessionSnapshot {
  app::AppState app_state{app::AppState::Starting};
  bool kill_switch_armed{false};
  std::string kill_reason;
  bool ws_connected{false};
  std::uint64_t ws_reconnects{0};
  std::uint64_t ticks{0};
  int orders_sent{0};
  int fills{0};
  int stops_amended{0};
  core::Money equity_micro{0};
  core::Money balance_micro{0};
  core::Money hwm_micro{0};
  core::Price primary_price_micro{0};
  std::map<std::string, core::Price> asset_prices_micro;
  std::vector<account::Position> open_positions;
};

struct HyperliquidSessionSummary {
  bool ok{false};
  std::string error;
  std::string display_strategy_name;
  std::string base_url;
  std::string signer_address;
  std::string user_address;
  std::size_t meta_assets{0};
  std::size_t initial_open_positions{0};
  app::AppState final_state{app::AppState::Halted};
  bool kill_switch_armed{false};
  std::string kill_reason;
  std::uint64_t ticks_processed{0};
  int intents_sent{0};
  int fills{0};
  int stops_amended{0};
  std::uint64_t ws_reconnects{0};
  int orphan_orders_swept{0};
  int wal_reconciled_live{0};
  int wal_abandoned{0};
  int blind_transitions{0};
  int blind_recoveries{0};
  core::Money final_equity_micro{0};
};

struct HyperliquidSessionCallbacks {
  // Structured lifecycle/event callback ("info" | "ok" | "warn" | "error").
  std::function<void(std::string_view level, std::string_view msg)> on_event;
  // Telemetry update callback fired on state transitions, batches, reconciles, and shutdown.
  std::function<void(const HyperliquidSessionSnapshot&)> on_telemetry;
  // Optional interruptible sleep override for REST polling mode (defaults to 50ms-sliced sleep).
  std::function<void(int ms, const std::atomic<bool>& stop_req,
                     const std::atomic<bool>& kill_req)>
      sleep_fn;
};

// Single canonical live/dry-run Hyperliquid session engine shared by CLI (HyperliquidRunner),
// Web Dashboard (SessionController), and deterministic offline replay harnesses.
// Guarantees identical safety invariants across every entrypoint:
//   - double-guarded mainnet gate
//   - SQLite WAL crash recovery (HWM, UTC daily_reset, loss-streak cooldown, trailing stops)
//   - startup orphan-order detection & cancel_all sweep + reconcile_unresolved()
//   - live WS mid propagation to HyperliquidExecutor::close()
//   - monotonic breakeven/trailing-stop L1 amendment via TrailingStopTracker
//   - WS disconnect/silence BLIND mode & 2x clean-reconcile recovery
//   - automatic + manual KillSwitch -> FLATTENING -> flatten_all() -> HALTED
class HyperliquidSession {
 public:
  using StrategyFactory = std::function<std::unique_ptr<strategy::Strategy>(
      std::string_view name, std::string_view params_path, std::string_view asset_base)>;

  HyperliquidSession(config::RuntimeConfig runtime_cfg,
                     HyperliquidSessionConfig session_cfg,
                     HyperliquidSigner signer,
                     HttpTransport& http,
                     WsTransport* ws_transport,
                     const core::Clock& clock,
                     HyperliquidSessionCallbacks callbacks = {});

  void set_strategy_factory(StrategyFactory factory) {
    strategy_factory_ = std::move(factory);
  }

  HyperliquidSessionSummary run(const std::atomic<bool>& stop_req,
                                const std::atomic<bool>& kill_req,
                                const std::function<std::string()>& kill_reason_fn = nullptr);

 private:
  config::RuntimeConfig runtime_cfg_;
  HyperliquidSessionConfig session_cfg_;
  HyperliquidSigner signer_;
  HttpTransport& http_;
  WsTransport* ws_transport_{nullptr};
  const core::Clock& clock_;
  HyperliquidSessionCallbacks callbacks_;
  StrategyFactory strategy_factory_;
};

}  // namespace quicktrade::venue
