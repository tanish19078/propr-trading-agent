#include "quicktrade/venue/hyperliquid_crypto.h"

#include <openssl/bn.h>
#include <openssl/crypto.h>
#include <openssl/ec.h>
#include <openssl/obj_mac.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "quicktrade/core/sha256.h"

namespace quicktrade::venue {

namespace {

// --- Keccak-f[1600] (original Keccak-256 with 0x01 padding) ------------------

constexpr std::uint64_t kKeccakRC[24] = {
    0x0000000000000001ULL, 0x0000000000008082ULL, 0x800000000000808aULL,
    0x8000000080008000ULL, 0x000000000000808bULL, 0x0000000080000001ULL,
    0x8000000080008081ULL, 0x8000000000008009ULL, 0x000000000000008aULL,
    0x0000000000000088ULL, 0x0000000080008009ULL, 0x000000008000000aULL,
    0x000000008000808bULL, 0x800000000000008bULL, 0x8000000000008089ULL,
    0x8000000000008003ULL, 0x8000000000008002ULL, 0x8000000000000080ULL,
    0x000000000000800aULL, 0x800000008000000aULL, 0x8000000080008081ULL,
    0x8000000000008080ULL, 0x0000000080000001ULL, 0x8000000080008008ULL,
};

constexpr int kKeccakRho[24] = {
    1,  3,  6,  10, 15, 21, 28, 36, 45, 55, 2,  14,
    27, 41, 56, 8,  25, 43, 62, 18, 39, 61, 20, 44,
};

constexpr int kKeccakPi[24] = {
    10, 7,  11, 17, 18, 3, 5,  16, 8,  21, 24, 4,
    15, 23, 19, 13, 12, 2, 20, 14, 22, 9,  6,  1,
};

inline std::uint64_t rotl64(std::uint64_t x, int n) noexcept {
  return (x << n) | (x >> (64 - n));
}

void keccak_f1600(std::uint64_t st[25]) noexcept {
  std::uint64_t bc[5];
  for (int r = 0; r < 24; ++r) {
    // Theta
    for (int i = 0; i < 5; ++i) {
      bc[i] = st[i] ^ st[i + 5] ^ st[i + 10] ^ st[i + 15] ^ st[i + 20];
    }
    for (int i = 0; i < 5; ++i) {
      const std::uint64_t t = bc[(i + 4) % 5] ^ rotl64(bc[(i + 1) % 5], 1);
      for (int j = 0; j < 25; j += 5) st[j + i] ^= t;
    }
    // Rho + Pi
    std::uint64_t t = st[1];
    for (int i = 0; i < 24; ++i) {
      const int j = kKeccakPi[i];
      bc[0] = st[j];
      st[j] = rotl64(t, kKeccakRho[i]);
      t = bc[0];
    }
    // Chi
    for (int j = 0; j < 25; j += 5) {
      for (int i = 0; i < 5; ++i) bc[i] = st[j + i];
      for (int i = 0; i < 5; ++i) {
        st[j + i] ^= (~bc[(i + 1) % 5]) & bc[(i + 2) % 5];
      }
    }
    // Iota
    st[0] ^= kKeccakRC[r];
  }
}

// --- Raw HMAC-SHA256 bytes for RFC 6979 (reuses hardware SHA-NI core::Sha256) -

Bytes32 hmac_sha256_raw(const std::uint8_t* key, std::size_t key_len,
                        const std::uint8_t* msg, std::size_t msg_len) noexcept {
  constexpr std::size_t kBlock = 64;
  std::uint8_t k[kBlock] = {0};
  if (key_len > kBlock) {
    auto d = core::Sha256::digest(
        std::string_view(reinterpret_cast<const char*>(key), key_len));
    std::memcpy(k, d.data(), d.size());
  } else if (key_len > 0) {
    std::memcpy(k, key, key_len);
  }
  std::uint8_t ipad[kBlock], opad[kBlock];
  for (std::size_t i = 0; i < kBlock; ++i) {
    ipad[i] = static_cast<std::uint8_t>(k[i] ^ 0x36);
    opad[i] = static_cast<std::uint8_t>(k[i] ^ 0x5c);
  }
  core::Sha256 inner;
  inner.update(ipad, kBlock);
  if (msg_len > 0) inner.update(msg, msg_len);
  const auto id = inner.finalize();

  core::Sha256 outer;
  outer.update(opad, kBlock);
  outer.update(id.data(), id.size());
  return outer.finalize();
}

// --- OpenSSL RAII wrappers ---------------------------------------------------

struct BnDel { void operator()(BIGNUM* p) const noexcept { BN_clear_free(p); } };
struct CtxDel { void operator()(BN_CTX* p) const noexcept { BN_CTX_free(p); } };
struct GrpDel { void operator()(EC_GROUP* p) const noexcept { EC_GROUP_free(p); } };
struct PtDel { void operator()(EC_POINT* p) const noexcept { EC_POINT_free(p); } };

using BnPtr = std::unique_ptr<BIGNUM, BnDel>;
using CtxPtr = std::unique_ptr<BN_CTX, CtxDel>;
using GrpPtr = std::unique_ptr<EC_GROUP, GrpDel>;
using PtPtr = std::unique_ptr<EC_POINT, PtDel>;

int hex_nibble(char c) noexcept {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

bool parse_hex_bytes(std::string_view hex, std::uint8_t* out, std::size_t expected_bytes) {
  if (hex.size() >= 2 && hex[0] == '0' && (hex[1] == 'x' || hex[1] == 'X')) {
    hex.remove_prefix(2);
  }
  if (hex.size() != expected_bytes * 2) return false;
  for (std::size_t i = 0; i < expected_bytes; ++i) {
    const int hi = hex_nibble(hex[i * 2]);
    const int lo = hex_nibble(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    out[i] = static_cast<std::uint8_t>((hi << 4) | lo);
  }
  return true;
}

void write_u64_be(std::vector<std::uint8_t>& out, std::uint64_t v) {
  for (int i = 7; i >= 0; --i) {
    out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF));
  }
}

std::string lowercase_copy(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

constexpr std::uint64_t pow10_u64(int n) noexcept {
  std::uint64_t v = 1;
  for (int i = 0; i < n; ++i) v *= 10;
  return v;
}

std::string format_uint_scaled(std::uint64_t val, int decimals) {
  if (decimals <= 0) return std::to_string(val);
  const std::uint64_t scale = pow10_u64(decimals);
  const std::uint64_t whole = val / scale;
  std::uint64_t frac = val % scale;
  std::string out = std::to_string(whole);
  if (frac == 0) return out;
  out.push_back('.');
  char fbuf[16];
  for (int i = decimals - 1; i >= 0; --i) {
    fbuf[i] = static_cast<char>('0' + (frac % 10));
    frac /= 10;
  }
  int len = decimals;
  while (len > 0 && fbuf[len - 1] == '0') --len;
  out.append(fbuf, static_cast<std::size_t>(len));
  return out;
}

}  // namespace

// --- Keccak-256 --------------------------------------------------------------

Bytes32 keccak256(const void* data, std::size_t len) noexcept {
  constexpr std::size_t kRate = 136;
  std::uint64_t st[25] = {0};
  const auto* p = static_cast<const std::uint8_t*>(data);

  while (len >= kRate) {
    for (std::size_t i = 0; i < kRate / 8; ++i) {
      std::uint64_t lane = 0;
      std::memcpy(&lane, p + i * 8, 8);
      st[i] ^= lane;
    }
    keccak_f1600(st);
    p += kRate;
    len -= kRate;
  }

  std::uint8_t block[kRate] = {0};
  if (len > 0) std::memcpy(block, p, len);
  block[len] = 0x01;
  block[kRate - 1] |= 0x80;
  for (std::size_t i = 0; i < kRate / 8; ++i) {
    std::uint64_t lane = 0;
    std::memcpy(&lane, block + i * 8, 8);
    st[i] ^= lane;
  }
  keccak_f1600(st);

  Bytes32 out{};
  std::memcpy(out.data(), st, 32);
  return out;
}

Bytes32 keccak256(std::string_view s) noexcept { return keccak256(s.data(), s.size()); }

Bytes32 keccak256(const std::vector<std::uint8_t>& buf) noexcept {
  return keccak256(buf.data(), buf.size());
}

// --- MessagePack Writer ------------------------------------------------------

void MsgPackWriter::write_map_header(std::size_t count) {
  if (count <= 15) {
    buf_.push_back(static_cast<std::uint8_t>(0x80 | count));
  } else {
    buf_.push_back(0xDE);
    buf_.push_back(static_cast<std::uint8_t>((count >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(count & 0xFF));
  }
}

void MsgPackWriter::write_array_header(std::size_t count) {
  if (count <= 15) {
    buf_.push_back(static_cast<std::uint8_t>(0x90 | count));
  } else {
    buf_.push_back(0xDC);
    buf_.push_back(static_cast<std::uint8_t>((count >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(count & 0xFF));
  }
}

void MsgPackWriter::write_str(std::string_view s) {
  const std::size_t n = s.size();
  if (n <= 31) {
    buf_.push_back(static_cast<std::uint8_t>(0xA0 | n));
  } else if (n <= 255) {
    buf_.push_back(0xD9);
    buf_.push_back(static_cast<std::uint8_t>(n));
  } else {
    buf_.push_back(0xDA);
    buf_.push_back(static_cast<std::uint8_t>((n >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(n & 0xFF));
  }
  buf_.insert(buf_.end(),
              reinterpret_cast<const std::uint8_t*>(s.data()),
              reinterpret_cast<const std::uint8_t*>(s.data()) + n);
}

void MsgPackWriter::write_bool(bool b) { buf_.push_back(b ? 0xC3 : 0xC2); }

void MsgPackWriter::write_uint(std::uint64_t v) {
  if (v <= 0x7F) {
    buf_.push_back(static_cast<std::uint8_t>(v));
  } else if (v <= 0xFF) {
    buf_.push_back(0xCC);
    buf_.push_back(static_cast<std::uint8_t>(v));
  } else if (v <= 0xFFFF) {
    buf_.push_back(0xCD);
    buf_.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    buf_.push_back(static_cast<std::uint8_t>(v & 0xFF));
  } else if (v <= 0xFFFFFFFFULL) {
    buf_.push_back(0xCE);
    for (int i = 3; i >= 0; --i) {
      buf_.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF));
    }
  } else {
    buf_.push_back(0xCF);
    write_u64_be(buf_, v);
  }
}

// --- Hyperliquid L1 Action Packing & EIP-712 Digest --------------------------

namespace {

void write_order_wire_mp(MsgPackWriter& w, const HlOrderWire& o) {
  const std::size_t fields = o.cloid.has_value() ? 7 : 6;
  w.write_map_header(fields);
  w.write_str("a");
  w.write_uint(o.asset);
  w.write_str("b");
  w.write_bool(o.is_buy);
  w.write_str("p");
  w.write_str(o.price);
  w.write_str("s");
  w.write_str(o.size);
  w.write_str("r");
  w.write_bool(o.reduce_only);
  w.write_str("t");
  w.write_map_header(1);
  if (!o.is_trigger) {
    w.write_str("limit");
    w.write_map_header(1);
    w.write_str("tif");
    w.write_str(o.tif);
  } else {
    w.write_str("trigger");
    w.write_map_header(3);
    w.write_str("isMarket");
    w.write_bool(o.trigger_is_market);
    w.write_str("triggerPx");
    w.write_str(o.trigger_px);
    w.write_str("tpsl");
    w.write_str(o.tpsl);
  }
  if (o.cloid.has_value()) {
    w.write_str("c");
    w.write_str(*o.cloid);
  }
}

}  // namespace

std::vector<std::uint8_t> pack_order_action(const std::vector<HlOrderWire>& orders,
                                            std::string_view grouping) {
  MsgPackWriter w;
  // Exact key order from hyperliquid-python-sdk::order_wires_to_order_action:
  // {"type": "order", "orders": [...], "grouping": "..."}
  w.write_map_header(3);
  w.write_str("type");
  w.write_str("order");
  w.write_str("orders");
  w.write_array_header(orders.size());
  for (const auto& o : orders) {
    write_order_wire_mp(w, o);
  }
  w.write_str("grouping");
  w.write_str(grouping);
  return w.bytes();
}

std::vector<std::uint8_t> pack_cancel_action(const std::vector<HlCancelWire>& cancels) {
  MsgPackWriter w;
  w.write_map_header(2);
  w.write_str("type");
  w.write_str("cancel");
  w.write_str("cancels");
  w.write_array_header(cancels.size());
  for (const auto& c : cancels) {
    w.write_map_header(2);
    w.write_str("a");
    w.write_uint(c.asset);
    w.write_str("o");
    w.write_uint(c.oid);
  }
  return w.bytes();
}

std::vector<std::uint8_t> pack_modify_action(std::uint64_t oid, const HlOrderWire& order) {
  MsgPackWriter w;
  // Exact key order from hyperliquid-python-sdk::modify_order:
  // {"type": "modify", "oid": oid, "order": {...}}
  w.write_map_header(3);
  w.write_str("type");
  w.write_str("modify");
  w.write_str("oid");
  w.write_uint(oid);
  w.write_str("order");
  write_order_wire_mp(w, order);
  return w.bytes();
}

Bytes32 l1_action_hash(const std::vector<std::uint8_t>& action_msgpack,
                       std::uint64_t nonce_ms,
                       const std::optional<Address20>& vault) {
  const std::size_t total =
      action_msgpack.size() + 8 + 1 + (vault.has_value() ? 20u : 0u);
  auto encode_into = [&](std::uint8_t* dst) {
    if (!action_msgpack.empty()) {
      std::memcpy(dst, action_msgpack.data(), action_msgpack.size());
    }
    std::size_t off = action_msgpack.size();
    for (int shift = 56; shift >= 0; shift -= 8) {
      dst[off++] = static_cast<std::uint8_t>((nonce_ms >> shift) & 0xFF);
    }
    if (vault.has_value()) {
      dst[off++] = 0x01;
      std::memcpy(dst + off, vault->data(), 20);
    } else {
      dst[off++] = 0x00;
    }
  };
  if (total <= 512) {
    std::uint8_t stack_buf[512];
    encode_into(stack_buf);
    return keccak256(stack_buf, total);
  }
  std::vector<std::uint8_t> buf(total);
  encode_into(buf.data());
  return keccak256(buf);
}

Bytes32 eip712_phantom_agent_digest(const Bytes32& connection_id, bool is_mainnet) {
  // Precompute constant domain separator once:
  // EIP712Domain(name="Exchange", version="1", chainId=1337, verifyingContract=0x0)
  static const Bytes32 kDomainSep = []() {
    const Bytes32 type_hash = keccak256(
        "EIP712Domain(string name,string version,uint256 chainId,address verifyingContract)");
    const Bytes32 name_hash = keccak256("Exchange");
    const Bytes32 ver_hash = keccak256("1");
    Bytes32 chain_id{};
    chain_id[30] = static_cast<std::uint8_t>((1337 >> 8) & 0xFF);
    chain_id[31] = static_cast<std::uint8_t>(1337 & 0xFF);
    Bytes32 zero_addr{};

    std::uint8_t enc[5 * 32];
    std::memcpy(enc + 0, type_hash.data(), 32);
    std::memcpy(enc + 32, name_hash.data(), 32);
    std::memcpy(enc + 64, ver_hash.data(), 32);
    std::memcpy(enc + 96, chain_id.data(), 32);
    std::memcpy(enc + 128, zero_addr.data(), 32);
    return keccak256(enc, sizeof(enc));
  }();

  static const Bytes32 kAgentTypeHash =
      keccak256("Agent(string source,bytes32 connectionId)");
  static const Bytes32 kMainnetSourceHash = keccak256("a");
  static const Bytes32 kTestnetSourceHash = keccak256("b");

  std::uint8_t struct_enc[3 * 32];
  std::memcpy(struct_enc + 0, kAgentTypeHash.data(), 32);
  std::memcpy(struct_enc + 32,
              (is_mainnet ? kMainnetSourceHash : kTestnetSourceHash).data(), 32);
  std::memcpy(struct_enc + 64, connection_id.data(), 32);
  const Bytes32 struct_hash = keccak256(struct_enc, sizeof(struct_enc));

  std::uint8_t preimage[66];
  preimage[0] = 0x19;
  preimage[1] = 0x01;
  std::memcpy(preimage + 2, kDomainSep.data(), 32);
  std::memcpy(preimage + 34, struct_hash.data(), 32);
  return keccak256(preimage, sizeof(preimage));
}

// --- Process-wide precomputed secp256k1 parameters & zero-TLS BN_CTX pool ----
namespace {

struct Secp256k1Params {
  GrpPtr group;
  BnPtr order;
  BnPtr half_order;
  bool ok{false};

  Secp256k1Params()
      : group(EC_GROUP_new_by_curve_name(NID_secp256k1)),
        order(BN_new()),
        half_order(BN_new()) {
    CtxPtr tmp(BN_CTX_new());
    if (group && order && half_order && tmp &&
        EC_GROUP_get_order(group.get(), order.get(), tmp.get()) == 1) {
      BN_rshift1(half_order.get(), order.get());
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
#endif
      (void)EC_GROUP_precompute_mult(group.get(), tmp.get());
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
      ok = true;
    }
  }
};

const Secp256k1Params& secp256k1_params() {
  static const Secp256k1Params kParams;
  return kParams;
}

// Mutex-guarded bounded pool of reusable BN_CTX handles (ZERO thread_local destructors,
// preserving MSYS2 MinGW worker-thread safety).
class ScopedBnCtx {
 public:
  ScopedBnCtx() {
    auto& pool = pool_state_();
    {
      std::lock_guard<std::mutex> lock(pool.mu);
      if (!pool.free_list.empty()) {
        ctx_ = std::move(pool.free_list.back());
        pool.free_list.pop_back();
      }
    }
    if (!ctx_) ctx_.reset(BN_CTX_new());
    if (ctx_) BN_CTX_start(ctx_.get());
  }

  ~ScopedBnCtx() {
    if (!ctx_) return;
    BN_CTX_end(ctx_.get());
    if (poisoned_) return;
    auto& pool = pool_state_();
    std::lock_guard<std::mutex> lock(pool.mu);
    if (pool.free_list.size() < 8) {
      pool.free_list.push_back(std::move(ctx_));
    }
  }

  ScopedBnCtx(const ScopedBnCtx&) = delete;
  ScopedBnCtx& operator=(const ScopedBnCtx&) = delete;

  BN_CTX* get() const noexcept { return ctx_.get(); }
  void mark_poisoned() noexcept { poisoned_ = true; }
  explicit operator bool() const noexcept { return static_cast<bool>(ctx_); }

 private:
  struct PoolState {
    std::mutex mu;
    std::vector<CtxPtr> free_list;
  };
  static PoolState& pool_state_() {
    static PoolState s;
    return s;
  }

  CtxPtr ctx_;
  bool poisoned_{false};
};

// Always wipes secret BIGNUM limbs (private key / RFC 6979 nonce intermediates)
// before BN_CTX_end() / BN_CTX_free().
struct SecretBnWiper {
  BIGNUM* bns[4]{nullptr, nullptr, nullptr, nullptr};
  ~SecretBnWiper() noexcept {
    for (BIGNUM* b : bns) {
      if (b) BN_clear(b);
    }
  }
};

// Dedicated per-call signing BN_CTX: BN_CTX_free() cleanses all OpenSSL internal
// temporary BIGNUM pool limbs (EC_POINT_mul / BN_mod_inverse intermediates) on exit,
// so no key- or nonce-derived memory ever persists in a process-wide pool.
struct SigningBnCtx {
  CtxPtr ctx;
  SigningBnCtx() : ctx(BN_CTX_new()) {
    if (ctx) BN_CTX_start(ctx.get());
  }
  ~SigningBnCtx() {
    if (ctx) BN_CTX_end(ctx.get());
  }
  SigningBnCtx(const SigningBnCtx&) = delete;
  SigningBnCtx& operator=(const SigningBnCtx&) = delete;
  BN_CTX* get() const noexcept { return ctx.get(); }
  explicit operator bool() const noexcept { return static_cast<bool>(ctx); }
};

}  // namespace

// --- RFC 6979 secp256k1 Signer (OpenSSL BN + EC_GROUP) -----------------------

HyperliquidSigner::~HyperliquidSigner() {
  OPENSSL_cleanse(priv_key_.data(), priv_key_.size());
}

HyperliquidSigner::HyperliquidSigner(HyperliquidSigner&& other) noexcept
    : priv_key_(other.priv_key_),
      address_(other.address_),
      address_hex_(std::move(other.address_hex_)) {
  OPENSSL_cleanse(other.priv_key_.data(), other.priv_key_.size());
}

HyperliquidSigner& HyperliquidSigner::operator=(HyperliquidSigner&& other) noexcept {
  if (this != &other) {
    OPENSSL_cleanse(priv_key_.data(), priv_key_.size());
    priv_key_ = other.priv_key_;
    address_ = other.address_;
    address_hex_ = std::move(other.address_hex_);
    OPENSSL_cleanse(other.priv_key_.data(), other.priv_key_.size());
  }
  return *this;
}

core::Result<HyperliquidSigner> HyperliquidSigner::from_hex_key(std::string_view priv_hex) {
  HyperliquidSigner s;
  if (!parse_hex_bytes(priv_hex, s.priv_key_.data(), 32)) {
    return core::make_error(core::Error::Code::ParseError,
                            "invalid 32-byte hex private key");
  }

  const auto& params = secp256k1_params();
  SigningBnCtx ctx;
  if (!params.ok || !ctx) {
    return core::make_error(core::Error::Code::Unknown, "secp256k1 init failed");
  }
  BIGNUM* d = BN_CTX_get(ctx.get());
  SecretBnWiper wiper{{d, nullptr, nullptr, nullptr}};
  if (!d || !BN_bin2bn(s.priv_key_.data(), 32, d)) {
    return core::make_error(core::Error::Code::Unknown, "secp256k1 init failed");
  }
  if (BN_is_zero(d) || BN_cmp(d, params.order.get()) >= 0) {
    return core::make_error(core::Error::Code::ParseError, "private key out of curve range");
  }

  PtPtr pub(EC_POINT_new(params.group.get()));
  if (!pub || !EC_POINT_mul(params.group.get(), pub.get(), d, nullptr, nullptr, ctx.get())) {
    return core::make_error(core::Error::Code::Unknown, "public key derivation failed");
  }

  std::uint8_t uncomp[65];
  if (EC_POINT_point2oct(params.group.get(), pub.get(), POINT_CONVERSION_UNCOMPRESSED,
                         uncomp, sizeof(uncomp), ctx.get()) != 65) {
    return core::make_error(core::Error::Code::Unknown, "public key encoding failed");
  }
  const Bytes32 pub_hash = keccak256(uncomp + 1, 64);
  std::memcpy(s.address_.data(), pub_hash.data() + 12, 20);
  s.address_hex_ = bytes_to_hex_0x(s.address_.data(), 20);
  return s;
}

core::Result<HlSignature> HyperliquidSigner::sign_digest(const Bytes32& digest) const {
  const auto& params = secp256k1_params();
  SigningBnCtx ctx;
  if (!params.ok || !ctx) {
    return core::make_error(core::Error::Code::Unknown, "secp256k1 init failed");
  }
  const EC_GROUP* grp = params.group.get();
  const BIGNUM* n = params.order.get();
  const BIGNUM* half_n = params.half_order.get();

  BIGNUM* d = BN_CTX_get(ctx.get());
  BIGNUM* z = BN_CTX_get(ctx.get());
  BIGNUM* z_mod = BN_CTX_get(ctx.get());
  BIGNUM* k = BN_CTX_get(ctx.get());
  BIGNUM* rx = BN_CTX_get(ctx.get());
  BIGNUM* ry = BN_CTX_get(ctx.get());
  BIGNUM* r = BN_CTX_get(ctx.get());
  BIGNUM* k_inv = BN_CTX_get(ctx.get());
  BIGNUM* rd = BN_CTX_get(ctx.get());
  BIGNUM* s = BN_CTX_get(ctx.get());
  SecretBnWiper wiper{{d, k, k_inv, rd}};
  PtPtr R(EC_POINT_new(grp));
  if (!d || !z || !z_mod || !k || !rx || !ry || !r || !k_inv || !rd || !s || !R ||
      !BN_bin2bn(priv_key_.data(), 32, d) || !BN_bin2bn(digest.data(), 32, z)) {
    return core::make_error(core::Error::Code::Unknown, "BN alloc failed");
  }

  // Reduce digest mod n into h1_bytes (RFC 6979 §3.2).
  BN_nnmod(z_mod, z, n, ctx.get());
  Bytes32 h1{};
  BN_bn2binpad(z_mod, h1.data(), 32);

  // RFC 6979 HMAC-DRBG initialization.
  Bytes32 V, K;
  V.fill(0x01);
  K.fill(0x00);

  std::uint8_t buf[32 + 1 + 32 + 32];
  std::memcpy(buf, V.data(), 32);
  buf[32] = 0x00;
  std::memcpy(buf + 33, priv_key_.data(), 32);
  std::memcpy(buf + 65, h1.data(), 32);
  K = hmac_sha256_raw(K.data(), 32, buf, sizeof(buf));
  V = hmac_sha256_raw(K.data(), 32, V.data(), 32);

  std::memcpy(buf, V.data(), 32);
  buf[32] = 0x01;
  std::memcpy(buf + 33, priv_key_.data(), 32);
  std::memcpy(buf + 65, h1.data(), 32);
  K = hmac_sha256_raw(K.data(), 32, buf, sizeof(buf));
  V = hmac_sha256_raw(K.data(), 32, V.data(), 32);
  OPENSSL_cleanse(buf, sizeof(buf));

  for (int attempt = 0; attempt < 64; ++attempt) {
    V = hmac_sha256_raw(K.data(), 32, V.data(), 32);
    BN_bin2bn(V.data(), 32, k);
    if (!BN_is_zero(k) && BN_cmp(k, n) < 0) {
      if (EC_POINT_mul(grp, R.get(), k, nullptr, nullptr, ctx.get()) &&
          EC_POINT_get_affine_coordinates(grp, R.get(), rx, ry, ctx.get()) &&
          BN_cmp(rx, n) < 0) {
        BN_nnmod(r, rx, n, ctx.get());
        if (!BN_is_zero(r) && BN_mod_inverse(k_inv, k, n, ctx.get())) {
          // s = k^-1 * (z + r * d) mod n
          BN_mod_mul(rd, r, d, n, ctx.get());
          BN_mod_add(s, z_mod, rd, n, ctx.get());
          BN_mod_mul(s, s, k_inv, n, ctx.get());
          if (!BN_is_zero(s)) {
            int rec_id = BN_is_odd(ry) ? 1 : 0;
            // EIP-2 low-S normalization.
            if (BN_cmp(s, half_n) > 0) {
              BN_sub(s, n, s);
              rec_id ^= 1;
            }
            Bytes32 r_bytes{}, s_bytes{};
            BN_bn2binpad(r, r_bytes.data(), 32);
            BN_bn2binpad(s, s_bytes.data(), 32);
            OPENSSL_cleanse(V.data(), V.size());
            OPENSSL_cleanse(K.data(), K.size());
            return HlSignature{
                .r = bytes_to_hex_0x(r_bytes.data(), 32),
                .s = bytes_to_hex_0x(s_bytes.data(), 32),
                .v = 27 + rec_id,
            };
          }
        }
      }
    }
    std::uint8_t retry[33];
    std::memcpy(retry, V.data(), 32);
    retry[32] = 0x00;
    K = hmac_sha256_raw(K.data(), 32, retry, sizeof(retry));
    V = hmac_sha256_raw(K.data(), 32, V.data(), 32);
    OPENSSL_cleanse(retry, sizeof(retry));
  }
  OPENSSL_cleanse(V.data(), V.size());
  OPENSSL_cleanse(K.data(), K.size());
  return core::make_error(core::Error::Code::Unknown, "RFC 6979 nonce generation failed");
}

core::Result<HlSignature> HyperliquidSigner::sign_l1_action(
    const std::vector<std::uint8_t>& action_msgpack,
    std::uint64_t nonce_ms,
    bool is_mainnet,
    const std::optional<Address20>& vault) const {
  const Bytes32 conn_id = l1_action_hash(action_msgpack, nonce_ms, vault);
  const Bytes32 digest = eip712_phantom_agent_digest(conn_id, is_mainnet);
  return sign_digest(digest);
}

bool HyperliquidSigner::verify_digest(const Bytes32& digest,
                                      const HlSignature& sig,
                                      std::string_view expected_address_hex) {
  if (sig.v != 27 && sig.v != 28) return false;
  Bytes32 r_bytes{}, s_bytes{};
  if (!parse_hex_bytes(sig.r, r_bytes.data(), 32) ||
      !parse_hex_bytes(sig.s, s_bytes.data(), 32)) {
    return false;
  }

  const auto& params = secp256k1_params();
  ScopedBnCtx ctx;
  if (!params.ok || !ctx) return false;
  const EC_GROUP* grp = params.group.get();
  const BIGNUM* n = params.order.get();

  BIGNUM* r = BN_CTX_get(ctx.get());
  BIGNUM* s = BN_CTX_get(ctx.get());
  BIGNUM* z = BN_CTX_get(ctx.get());
  BIGNUM* r_inv = BN_CTX_get(ctx.get());
  BIGNUM* u1 = BN_CTX_get(ctx.get());
  BIGNUM* u2 = BN_CTX_get(ctx.get());
  BIGNUM* z_neg = BN_CTX_get(ctx.get());
  if (!r || !s || !z || !r_inv || !u1 || !u2 || !z_neg ||
      !BN_bin2bn(r_bytes.data(), 32, r) || !BN_bin2bn(s_bytes.data(), 32, s) ||
      !BN_bin2bn(digest.data(), 32, z)) {
    ctx.mark_poisoned();
    return false;
  }
  if (BN_is_zero(r) || BN_cmp(r, n) >= 0 || BN_is_zero(s) || BN_cmp(s, n) >= 0) {
    return false;
  }

  // Reconstruct R on secp256k1 from x = r and y_bit = (v - 27).
  PtPtr R(EC_POINT_new(grp));
  if (!R || !EC_POINT_set_compressed_coordinates(grp, R.get(), r, sig.v - 27, ctx.get())) {
    return false;
  }

  // Q = r^-1 * (s * R - z * G)
  if (!BN_mod_inverse(r_inv, r, n, ctx.get())) return false;
  BN_nnmod(z, z, n, ctx.get());
  BN_sub(z_neg, n, z);
  BN_nnmod(z_neg, z_neg, n, ctx.get());
  BN_mod_mul(u1, z_neg, r_inv, n, ctx.get());
  BN_mod_mul(u2, s, r_inv, n, ctx.get());

  PtPtr Q(EC_POINT_new(grp));
  if (!Q || !EC_POINT_mul(grp, Q.get(), u1, R.get(), u2, ctx.get())) {
    return false;
  }

  std::uint8_t uncomp[65];
  if (EC_POINT_point2oct(grp, Q.get(), POINT_CONVERSION_UNCOMPRESSED,
                         uncomp, sizeof(uncomp), ctx.get()) != 65) {
    return false;
  }
  const Bytes32 pub_hash = keccak256(uncomp + 1, 64);
  const std::string recovered = bytes_to_hex_0x(pub_hash.data() + 12, 20);
  return recovered == lowercase_copy(expected_address_hex);
}

// --- Hyperliquid Wire Formatting Helpers -------------------------------------

std::string format_hl_size(core::Qty qty_nano, int sz_decimals) {
  if (qty_nano <= 0) return "0";
  const int dec = std::clamp(sz_decimals, 0, 9);
  const std::uint64_t div = pow10_u64(9 - dec);
  // Truncate down so wire size never exceeds risk-approved quantity.
  const std::uint64_t scaled = static_cast<std::uint64_t>(qty_nano) / div;
  return format_uint_scaled(scaled, dec);
}

std::string format_hl_price(core::Price price_micro, int sz_decimals, bool round_up) {
  if (price_micro <= 0) return "0";
  // Perp rule: max decimal places = max(0, 6 - sz_decimals), and max 5 significant
  // figures (whole integers are always permitted regardless of digit count).
  const int max_dec = std::clamp(6 - sz_decimals, 0, 6);
  const std::uint64_t drop_div = pow10_u64(6 - max_dec);
  std::uint64_t scaled = round_up
                             ? (static_cast<std::uint64_t>(price_micro) + drop_div - 1) / drop_div
                             : static_cast<std::uint64_t>(price_micro) / drop_div;

  // Count significant digits of `scaled` (with `max_dec` fractional digits).
  const std::uint64_t whole = scaled / pow10_u64(max_dec);
  int int_digits = 0;
  for (std::uint64_t w = whole; w > 0; w /= 10) ++int_digits;

  int eff_dec = max_dec;
  if (int_digits >= 5) {
    // Integer part already has >= 5 sig figs -> drop all fractional digits.
    eff_dec = 0;
    const std::uint64_t d = pow10_u64(max_dec);
    scaled = round_up ? (scaled + d - 1) / d : scaled / d;
  } else if (int_digits > 0) {
    // Keep at most (5 - int_digits) fractional digits.
    const int allowed_dec = std::min(max_dec, 5 - int_digits);
    if (allowed_dec < max_dec) {
      const std::uint64_t d = pow10_u64(max_dec - allowed_dec);
      scaled = round_up ? (scaled + d - 1) / d : scaled / d;
      eff_dec = allowed_dec;
    }
  } else if (scaled > 0) {
    // Sub-$1 price: count digits in `scaled` and keep <= 5 sig figs.
    int total_sig = 0;
    for (std::uint64_t t = scaled; t > 0; t /= 10) ++total_sig;
    if (total_sig > 5) {
      const int cut = total_sig - 5;
      const std::uint64_t d = pow10_u64(cut);
      scaled = round_up ? (scaled + d - 1) / d : scaled / d;
      eff_dec = std::max(0, max_dec - cut);
    }
  }
  return format_uint_scaled(scaled, eff_dec);
}

std::string cloid_from_id(std::string_view intent_id) {
  const Bytes32 h = keccak256(intent_id);
  return bytes_to_hex_0x(h.data(), 16);  // 128-bit 0x-prefixed hex
}

core::Result<Address20> parse_eth_address(std::string_view hex) {
  Address20 addr{};
  if (!parse_hex_bytes(hex, addr.data(), 20)) {
    return core::make_error(core::Error::Code::ParseError, "invalid 20-byte hex address");
  }
  return addr;
}

std::string bytes_to_hex_0x(const std::uint8_t* data, std::size_t n) {
  static constexpr char kHex[16] = {
      '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  std::string out;
  out.resize(2 + n * 2);
  out[0] = '0';
  out[1] = 'x';
  for (std::size_t i = 0; i < n; ++i) {
    out[2 + i * 2] = kHex[(data[i] >> 4) & 0xF];
    out[2 + i * 2 + 1] = kHex[data[i] & 0xF];
  }
  return out;
}

}  // namespace quicktrade::venue
