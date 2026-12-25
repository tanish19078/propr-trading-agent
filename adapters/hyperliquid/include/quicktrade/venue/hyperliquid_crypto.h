#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "quicktrade/core/result.h"
#include "quicktrade/core/types.h"

namespace quicktrade::venue {

using Bytes32 = std::array<std::uint8_t, 32>;
using Address20 = std::array<std::uint8_t, 20>;

// Original Ethereum Keccak-256 (0x01 domain padding, NOT NIST SHA3-256).
Bytes32 keccak256(const void* data, std::size_t len) noexcept;
Bytes32 keccak256(std::string_view s) noexcept;
Bytes32 keccak256(const std::vector<std::uint8_t>& buf) noexcept;

// Minimal deterministic MessagePack writer matching Hyperliquid's L1 action schema.
class MsgPackWriter {
 public:
  void write_map_header(std::size_t count);
  void write_array_header(std::size_t count);
  void write_str(std::string_view s);
  void write_bool(bool b);
  void write_uint(std::uint64_t v);

  const std::vector<std::uint8_t>& bytes() const noexcept { return buf_; }
  void clear() noexcept { buf_.clear(); }

 private:
  std::vector<std::uint8_t> buf_;
};

// Exact Hyperliquid wire types (strict key order matching hyperliquid-python-sdk).
struct HlOrderWire {
  std::uint32_t asset{0};          // "a"
  bool is_buy{true};               // "b"
  std::string price;               // "p" (trimmed, <=5 sig figs, <= 6-szDecimals)
  std::string size;                // "s" (trimmed, <= szDecimals)
  bool reduce_only{false};         // "r"
  bool is_trigger{false};          // false => limit{tif}, true => trigger{isMarket,triggerPx,tpsl}
  std::string tif{"Ioc"};          // "Ioc" | "Gtc" | "Alo"
  bool trigger_is_market{true};    // "isMarket"
  std::string trigger_px;          // "triggerPx"
  std::string tpsl;                // "sl" | "tp"
  std::optional<std::string> cloid;  // optional "c" ("0x" + 32 hex chars)
};

struct HlCancelWire {
  std::uint32_t asset{0};  // "a"
  std::uint64_t oid{0};    // "o"
};

struct HlSignature {
  std::string r;  // "0x" + 64 lowercase hex
  std::string s;  // "0x" + 64 lowercase hex
  int v{27};      // 27 | 28
};

// Encode Hyperliquid L1 actions into exact MessagePack bytes.
std::vector<std::uint8_t> pack_order_action(const std::vector<HlOrderWire>& orders,
                                            std::string_view grouping);
std::vector<std::uint8_t> pack_cancel_action(const std::vector<HlCancelWire>& cancels);
std::vector<std::uint8_t> pack_modify_action(std::uint64_t oid, const HlOrderWire& order);

// Compute Hyperliquid L1 connectionId = keccak256(msgpack(action) || u64_be(nonce) || vault_marker).
Bytes32 l1_action_hash(const std::vector<std::uint8_t>& action_msgpack,
                       std::uint64_t nonce_ms,
                       const std::optional<Address20>& vault = std::nullopt);

// Compute EIP-712 Phantom Agent digest:
//   domain: Exchange / version "1" / chainId 1337 / verifyingContract 0x0
//   Agent(string source, bytes32 connectionId) where source = "a" (mainnet) | "b" (testnet)
Bytes32 eip712_phantom_agent_digest(const Bytes32& connection_id, bool is_mainnet);

// Deterministic RFC 6979 secp256k1 signer for Hyperliquid L1 actions.
class HyperliquidSigner {
 public:
  HyperliquidSigner() = default;
  ~HyperliquidSigner();
  HyperliquidSigner(const HyperliquidSigner&) = default;
  HyperliquidSigner& operator=(const HyperliquidSigner&) = default;
  HyperliquidSigner(HyperliquidSigner&& other) noexcept;
  HyperliquidSigner& operator=(HyperliquidSigner&& other) noexcept;

  static core::Result<HyperliquidSigner> from_hex_key(std::string_view priv_hex);

  // Lowercase 0x-prefixed 40-hex Ethereum address derived from the private key.
  const std::string& address_hex() const noexcept { return address_hex_; }
  const Address20& address_bytes() const noexcept { return address_; }

  // Sign an arbitrary 32-byte digest with RFC 6979 + EIP-2 low-S normalization.
  core::Result<HlSignature> sign_digest(const Bytes32& digest) const;

  // End-to-end L1 action signing (action_hash -> EIP-712 phantom agent -> ECDSA).
  core::Result<HlSignature> sign_l1_action(
      const std::vector<std::uint8_t>& action_msgpack,
      std::uint64_t nonce_ms,
      bool is_mainnet,
      const std::optional<Address20>& vault = std::nullopt) const;

  // Verify a signature against a 32-byte digest and expected signer address.
  static bool verify_digest(const Bytes32& digest,
                            const HlSignature& sig,
                            std::string_view expected_address_hex);

 private:
  Bytes32 priv_key_{};
  Address20 address_{};
  std::string address_hex_;
};

// Hyperliquid wire formatting helpers (pure integer math, zero float drift):
//   - size:  truncates down to `sz_decimals` places, strips trailing zeros
//   - price: perp rule (<= 5 significant figures unless integer, <= 6 - sz_decimals decimals),
//            strips trailing zeros
std::string format_hl_size(core::Qty qty_nano, int sz_decimals);
std::string format_hl_price(core::Price price_micro, int sz_decimals, bool round_up = false);

// Deterministic 128-bit 0x-prefixed client order ID from an internal intent ID.
std::string cloid_from_id(std::string_view intent_id);

// Parse a 0x-prefixed 40-hex Ethereum address.
core::Result<Address20> parse_eth_address(std::string_view hex);

// Hex helpers (lowercase, optional 0x prefix).
std::string bytes_to_hex_0x(const std::uint8_t* data, std::size_t n);

}  // namespace quicktrade::venue
