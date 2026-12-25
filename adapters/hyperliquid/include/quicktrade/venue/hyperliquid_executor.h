#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "quicktrade/account/account.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/result.h"
#include "quicktrade/core/types.h"
#include "quicktrade/exec/order_executor.h"
#include "quicktrade/venue/http_transport.h"
#include "quicktrade/venue/hyperliquid_crypto.h"

namespace quicktrade::venue {

inline constexpr std::string_view kHyperliquidTestnetUrl = "https://api.hyperliquid-testnet.xyz";
inline constexpr std::string_view kHyperliquidMainnetUrl = "https://api.hyperliquid.xyz";

struct HyperliquidConfig {
  bool mainnet{false};        // default: testnet
  bool allow_mainnet{false};  // explicit double opt-in guard for mainnet
  bool dry_run{false};        // sign and validate every action, but never POST /exchange
  std::string account_address;    // optional master address when signing via API agent wallet
  std::string vault_address;      // optional vault / subaccount address
  std::string base_url_override;  // optional test/proxy URL override
  long http_timeout_ms{5000};
  int close_slippage_bps{300};    // 3% aggressive IOC cap for emergency close()
  int sl_slippage_bps{500};       // 5% protective limit cap for isMarket trigger stops
};

struct AssetMeta {
  std::uint32_t asset_index{0};
  int sz_decimals{0};
  int max_leverage{1};
};

struct ClearinghouseSummary {
  core::Money account_value_micro{0};
  core::Money withdrawable_micro{0};
  core::Money total_margin_used_micro{0};
  core::Money total_upnl_micro{0};
  std::size_t open_positions{0};
};

struct PublicMarketInfo {
  std::string base_url;
  std::unordered_map<std::string, AssetMeta> meta;
  std::unordered_map<std::string, core::Price> mids;
};

struct HlCandle {
  std::int64_t open_ms{0};
  std::int64_t close_ms{0};
  std::string coin;
  core::Price open_micro{0};
  core::Price high_micro{0};
  core::Price low_micro{0};
  core::Price close_micro{0};
  core::Qty volume_nano{0};
  std::int64_t trades{0};
};

struct HlOpenOrder {
  std::string coin;
  std::uint32_t asset{0};
  std::uint64_t oid{0};
  bool is_buy{false};
  bool reduce_only{false};
  bool is_trigger{false};
  std::string order_type;  // e.g. "Stop Market", "Take Profit Market", "Limit"
  core::Price limit_px_micro{0};
  core::Price trigger_px_micro{0};
  core::Qty size_nano{0};
  std::string cloid;
};

// Live Hyperliquid Perps OrderExecutor.
//
// Safety invariants:
//   - Defaults to Hyperliquid Testnet (EIP-712 source="b").
//   - Refuses construction on mainnet unless BOTH `mainnet=true` AND `allow_mainnet=true`.
//   - `dry_run=true` performs full formatting, MsgPack packing, and EIP-712 signing,
//     never sends POST /exchange.
//   - Supports atomic `normalTpsl` bracket submission (entry + SL + TP in one L1 action).
class HyperliquidExecutor final : public exec::OrderExecutor {
 public:
  static core::Result<std::unique_ptr<HyperliquidExecutor>> create(
      HyperliquidConfig cfg,
      HyperliquidSigner signer,
      HttpTransport& http,
      const core::Clock& clock);

  // Read-only /info query (meta + allMids) requiring no private key.
  static core::Result<PublicMarketInfo> fetch_public_market_info(
      HttpTransport& http,
      bool mainnet = false,
      long timeout_ms = 5000,
      std::string_view base_url_override = {});

  // Read-only /info candleSnapshot query returning exact fixed-point OHLCV candles.
  // Automatically paginates multi-thousand candle windows cleanly without a private key.
  static core::Result<std::vector<HlCandle>> fetch_candles(
      HttpTransport& http,
      std::string_view coin,
      std::string_view interval,
      std::int64_t start_ms,
      std::int64_t end_ms,
      bool mainnet = false,
      long timeout_ms = 10000,
      std::string_view base_url_override = {});

  // exec::OrderExecutor interface
  schemas::v1::ExecutionReportV1 place(const schemas::v1::OrderCommandV1& cmd) override;
  schemas::v1::ExecutionReportV1 cancel_all() override;
  schemas::v1::ExecutionReportV1 close(const std::string& asset_base,
                                       const std::string& position_side,
                                       core::Qty quantity_nano) override;

  // Exchange info / reconciliation endpoints (POST /info)
  core::Result<std::size_t> refresh_meta();
  core::Result<std::unordered_map<std::string, core::Price>> fetch_all_mids();
  // Feed live WebSocket mid ticks into the executor cache so emergency close() and
  // clearinghouse position marks never rely on stale boot-time allMids prices.
  void update_mid(std::string_view coin, core::Price mid_micro, core::Nanos at_ns = 0);
  core::Result<ClearinghouseSummary> fetch_clearinghouse_state(account::Account& mirror);
  core::Result<std::vector<HlCancelWire>> fetch_open_orders();
  core::Result<std::vector<HlOpenOrder>> fetch_open_orders_detailed();

  // Atomically amend (or place if absent) a reduce-only stop-loss trigger order on Hyperliquid
  // using L1 `modify` (or fallback `positionTpsl` order). Returns the active stop oid (0 in dry_run).
  core::Result<std::uint64_t> amend_stop_loss(
      std::string_view asset_base,
      core::PositionSide side,
      core::Qty quantity_nano,
      core::Price new_stop_micro,
      std::optional<std::uint64_t> known_sl_oid = std::nullopt,
      std::string_view sl_cloid = {});

  // Accessors
  bool is_mainnet() const noexcept { return cfg_.mainnet; }
  bool is_dry_run() const noexcept { return cfg_.dry_run; }
  const std::string& base_url() const noexcept { return base_url_; }
  const std::string& signer_address() const noexcept { return signer_.address_hex(); }
  const std::string& user_address() const noexcept { return user_address_; }
  std::size_t meta_count() const;
  std::optional<AssetMeta> asset_meta(std::string_view coin) const;

 private:
  HyperliquidExecutor(HyperliquidConfig cfg,
                      HyperliquidSigner signer,
                      HttpTransport& http,
                      const core::Clock& clock,
                      std::string base_url,
                      std::string user_address,
                      std::optional<Address20> vault_bytes,
                      std::string vault_hex);

  std::uint64_t next_nonce_ms();
  core::Result<AssetMeta> resolve_asset_(std::string_view coin);
  schemas::v1::ExecutionReportV1 submit_orders_(const std::vector<HlOrderWire>& orders,
                                                std::string_view grouping,
                                                std::string_view command_uuid,
                                                std::string_view intent_uuid,
                                                core::Qty expected_wire_qty_nano);

  HyperliquidConfig cfg_;
  HyperliquidSigner signer_;
  HttpTransport& http_;
  const core::Clock& clock_;
  std::string base_url_;
  std::string info_url_;
  std::string exchange_url_;
  std::string user_address_;
  std::optional<Address20> vault_bytes_;
  std::string vault_hex_;

  mutable std::mutex meta_mu_;
  std::unordered_map<std::string, AssetMeta> meta_;

  struct MidSample {
    core::Price price_micro{0};
    core::Nanos at_ns{0};
  };

  mutable std::mutex mids_mu_;
  std::unordered_map<std::string, MidSample> last_mids_;

  std::mutex nonce_mu_;
  std::uint64_t last_nonce_ms_{0};
};

}  // namespace quicktrade::venue
