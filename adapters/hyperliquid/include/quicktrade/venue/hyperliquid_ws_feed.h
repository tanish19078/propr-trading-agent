#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

#include "quicktrade/core/clock.h"
#include "quicktrade/core/event_bus.h"
#include "quicktrade/venue/ws_client.h"

namespace quicktrade::venue {

inline constexpr std::string_view kHyperliquidTestnetWsUrl = "wss://api.hyperliquid-testnet.xyz/ws";
inline constexpr std::string_view kHyperliquidMainnetWsUrl = "wss://api.hyperliquid.xyz/ws";

struct HyperliquidWsConfig {
  bool mainnet{false};        // default: testnet
  std::string url_override;   // optional test/proxy wss:// URL override
  std::string asset_filter;   // optional single-coin filter (backwards-compatible)
  std::vector<std::string> asset_filters;  // optional multi-coin O(k) allMids filter
  std::string user_address;   // non-empty: also subscribe to userFills
  int ping_interval_ms{25000};
  int poll_slice_ms{100};
  int reconnect_min_ms{500};
  int reconnect_max_ms{8000};
};

struct WsParseStats {
  std::size_t ticks_emitted{0};
  std::size_t fills_emitted{0};
  std::size_t order_updates_emitted{0};
  bool is_pong{false};
  bool is_subscription_ack{false};
};

// Pure JSON message parser for Hyperliquid WebSocket channels (`allMids`, `userFills`, `pong`).
// Skips `userFills` historical snapshots (`isSnapshot: true`) and deduplicates by `tid`.
WsParseStats parse_hl_ws_message(std::string_view text,
                                 const std::vector<std::string>& asset_filters,
                                 core::Nanos now_ns,
                                 core::EventBus& bus,
                                 std::unordered_set<std::uint64_t>* seen_tids = nullptr);

WsParseStats parse_hl_ws_message(std::string_view text,
                                 std::string_view asset_filter,
                                 core::Nanos now_ns,
                                 core::EventBus& bus,
                                 std::unordered_set<std::uint64_t>* seen_tids = nullptr);

// Split comma-separated asset list (e.g. "BTC,ETH,SOL") into deduplicated uppercase symbols.
std::vector<std::string> parse_asset_list(std::string_view csv);

// Background Hyperliquid WebSocket feed publishing TickV1, FillV1, and WsStatusV1
// straight into core::EventBus with automatic keep-alive pings and exponential backoff reconnect.
class HyperliquidWsFeed {
 public:
  HyperliquidWsFeed(HyperliquidWsConfig cfg,
                    WsTransport& transport,
                    core::EventBus& bus,
                    const core::Clock& clock);
  ~HyperliquidWsFeed();

  HyperliquidWsFeed(const HyperliquidWsFeed&) = delete;
  HyperliquidWsFeed& operator=(const HyperliquidWsFeed&) = delete;

  void start();
  void stop();

  const std::string& url() const noexcept { return url_; }
  bool is_connected() const noexcept { return connected_.load(std::memory_order_acquire); }
  std::uint64_t messages_received() const noexcept {
    return messages_received_.load(std::memory_order_relaxed);
  }
  std::uint64_t ticks_published() const noexcept {
    return ticks_published_.load(std::memory_order_relaxed);
  }
  std::uint64_t fills_published() const noexcept {
    return fills_published_.load(std::memory_order_relaxed);
  }
  std::uint64_t order_updates_published() const noexcept {
    return order_updates_published_.load(std::memory_order_relaxed);
  }
  std::uint64_t reconnects() const noexcept {
    return reconnects_.load(std::memory_order_relaxed);
  }

 private:
  void loop_();
  void sleep_interruptible_ms_(int ms) const;

  HyperliquidWsConfig cfg_;
  WsTransport& ws_;
  core::EventBus& bus_;
  const core::Clock& clock_;
  std::string url_;

  std::atomic<bool> stop_{false};
  std::atomic<bool> connected_{false};
  std::atomic<std::uint64_t> messages_received_{0};
  std::atomic<std::uint64_t> ticks_published_{0};
  std::atomic<std::uint64_t> fills_published_{0};
  std::atomic<std::uint64_t> order_updates_published_{0};
  std::atomic<std::uint64_t> reconnects_{0};
  std::thread worker_;
};

}  // namespace quicktrade::venue
