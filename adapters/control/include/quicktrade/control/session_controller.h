#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "quicktrade/config/config.h"
#include "quicktrade/control/http_server.h"
#include "quicktrade/core/result.h"
#include "quicktrade/core/types.h"

namespace quicktrade::control {

struct StartSessionRequest {
  std::string mode{"sim"};         // "sim" | "hyperliquid"
  std::string strategy{"adaptive"};
  std::string asset{"BTC"};        // single coin or comma-separated CSV (e.g. "BTC,ETH,SOL")
  std::vector<std::string> assets; // optional explicit asset array (takes precedence when non-empty)
  bool dry_run{true};              // default safe dry-run in hyperliquid mode
  bool mainnet{false};             // blocked unless server launched with allow_mainnet
  int ticks{5000};                 // sim mode synthetic ticks per asset
  std::uint64_t seed{7};           // sim mode RNG seed
  int ticks_per_step{25};          // sim streaming batch size (bars per asset per step)
  int step_delay_ms{35};           // sim streaming delay between batches (0 = full speed)
};

// Thread-safe session orchestrator and HTTP JSON API router for the one-click dashboard.
// Drives either a real-time stepped ExchangeSimulator session or a live WebSocket
// HyperliquidExecutor session, enforcing all RiskEngine, KillSwitch, and mainnet guards.
class SessionController {
 public:
  SessionController(config::RuntimeConfig cfg, bool allow_mainnet = false);
  ~SessionController();

  SessionController(const SessionController&) = delete;
  SessionController& operator=(const SessionController&) = delete;

  core::Result<bool> start_session(const StartSessionRequest& req);
  void stop_session();
  void kill_and_flatten(std::string reason = "manual_halt");

  bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
  nlohmann::json status_json() const;
  std::string status_json_string() const;
  nlohmann::json strategies_json() const;
  nlohmann::json run_quick_benchmark() const;
  nlohmann::json run_hl_info_check() const;

  // Dispatch an HTTP request against the control plane API + embedded dashboard HTML.
  HttpReply handle_request(const HttpRequest& req, std::string_view dashboard_html);

 private:
  struct PositionView {
    std::string asset;
    std::string side;
    core::Qty qty_nano{0};
    core::Price entry_micro{0};
    core::Price mark_micro{0};
    core::Money upnl_micro{0};
  };

  struct EquityPoint {
    std::uint64_t tick{0};
    double equity_usd{0.0};
    double price_usd{0.0};
  };

  struct EventEntry {
    std::int64_t ts_s{0};
    std::string level;
    std::string msg;
  };

  struct Telemetry {
    std::string mode{"idle"};
    std::string strategy{"adaptive"};
    std::string asset{"BTC"};
    std::vector<std::string> assets{"BTC"};
    std::map<std::string, core::Price> asset_prices_micro;
    bool dry_run{true};
    bool mainnet{false};
    std::string app_state{"IDLE"};
    bool kill_switch_armed{false};
    std::string kill_reason;
    bool ws_connected{false};
    std::uint64_t ws_reconnects{0};
    std::uint64_t ticks{0};
    std::uint64_t total_ticks{0};
    int orders_sent{0};
    int fills{0};
    int closes{0};
    int wins{0};
    int losses{0};
    int breakeven_moves{0};
    core::Money initial_equity_micro{0};
    core::Money equity_micro{0};
    core::Money balance_micro{0};
    core::Money hwm_micro{0};
    core::Money max_dd_micro{0};
    core::Price last_price_micro{0};
    std::string error_msg;
    std::vector<PositionView> open_positions;
    std::deque<EquityPoint> equity_history;
    std::deque<EventEntry> recent_events;
  };

  std::string resolve_params_path_(std::string_view strategy_name) const;
  void push_event_(std::string level, std::string msg);
  void record_equity_point_(std::uint64_t tick, core::Money equity_micro, core::Price px_micro);
  void run_sim_loop_(StartSessionRequest req, std::string params_path);
#ifdef QUICKTRADE_HAS_HYPERLIQUID
  void run_hl_loop_(StartSessionRequest req, std::string params_path, std::string priv_hex);
#endif

  config::RuntimeConfig cfg_;
  bool allow_mainnet_{false};

  std::mutex lifecycle_mu_;
  std::thread worker_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_req_{false};
  std::atomic<bool> kill_req_{false};

  nlohmann::json build_status_json_locked_(bool is_running) const;

  mutable std::mutex state_mu_;
  Telemetry tel_;
  std::uint64_t telemetry_version_{1};
  mutable std::uint64_t cached_status_version_{0};
  mutable bool cached_status_running_{false};
  mutable std::string cached_status_json_;
};

}  // namespace quicktrade::control
