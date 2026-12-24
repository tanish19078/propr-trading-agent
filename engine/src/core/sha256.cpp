#include "quicktrade/core/sha256.h"

#include <algorithm>
#include <cstring>
#include <type_traits>

#if defined(__SHA__) && defined(__SSE4_1__)
#include <immintrin.h>
#define QUICKTRADE_HAVE_SHA_NI 1
#else
#define QUICKTRADE_HAVE_SHA_NI 0
#endif

namespace quicktrade::core {

namespace {

alignas(16) constexpr std::uint32_t kK[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2,
};

#if !QUICKTRADE_HAVE_SHA_NI
inline std::uint32_t rotr(std::uint32_t x, int n) noexcept {
  return (x >> n) | (x << (32 - n));
}

inline std::uint32_t load_be32(const std::uint8_t* p) noexcept {
  std::uint32_t v;
  std::memcpy(&v, p, sizeof(v));
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_bswap32(v);
#else
  return (static_cast<std::uint32_t>(p[0]) << 24) |
         (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) |
         static_cast<std::uint32_t>(p[3]);
#endif
}
#endif

inline void write_hex(const std::uint8_t* data, std::size_t n, char* out) noexcept {
  static constexpr char kHex[16] = {
      '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
  for (std::size_t i = 0; i < n; ++i) {
    out[i * 2] = kHex[(data[i] >> 4) & 0xF];
    out[i * 2 + 1] = kHex[data[i] & 0xF];
  }
}

// Per-thread 1-entry HMAC key cache storing pre-hashed ipad and opad midstates.
// Cuts SHA-256 block compressions in half for repeated signs/verifies under the
// same session secret. Kept trivially destructible and allocation-free so
// worker-thread teardown never invokes heap destructors or TLS atexit hooks.
struct HmacKeyCache {
  static constexpr std::size_t kMaxCachedKey = 128;
  char key_buf[kMaxCachedKey]{};
  std::size_t key_len{0};
  Sha256 inner_base;
  Sha256 outer_base;
  bool valid{false};

  void prepare(std::string_view k_sv) noexcept {
    if (valid && k_sv.size() == key_len &&
        (key_len == 0 || std::memcmp(key_buf, k_sv.data(), key_len) == 0)) {
      return;
    }
    constexpr std::size_t kBlock = 64;
    std::uint8_t k[kBlock] = {0};
    if (k_sv.size() > kBlock) {
      auto d = Sha256::digest(k_sv);
      std::memcpy(k, d.data(), d.size());
    } else if (!k_sv.empty()) {
      std::memcpy(k, k_sv.data(), k_sv.size());
    }
    std::uint8_t ipad[kBlock], opad[kBlock];
    for (std::size_t i = 0; i < kBlock; ++i) {
      ipad[i] = static_cast<std::uint8_t>(k[i] ^ 0x36);
      opad[i] = static_cast<std::uint8_t>(k[i] ^ 0x5c);
    }
    inner_base = Sha256{};
    inner_base.update(ipad, kBlock);
    outer_base = Sha256{};
    outer_base.update(opad, kBlock);
    if (k_sv.size() <= kMaxCachedKey) {
      if (!k_sv.empty()) std::memcpy(key_buf, k_sv.data(), k_sv.size());
      key_len = k_sv.size();
      valid = true;
    } else {
      key_len = 0;
      valid = false;
    }
  }
};

static_assert(std::is_trivially_destructible_v<HmacKeyCache>);

thread_local HmacKeyCache g_hmac_cache;

}  // namespace

Sha256::Sha256() noexcept {
  state_[0] = 0x6a09e667;
  state_[1] = 0xbb67ae85;
  state_[2] = 0x3c6ef372;
  state_[3] = 0xa54ff53a;
  state_[4] = 0x510e527f;
  state_[5] = 0x9b05688c;
  state_[6] = 0x1f83d9ab;
  state_[7] = 0x5be0cd19;
}

void Sha256::transform_(const std::uint8_t* block) noexcept {
#if QUICKTRADE_HAVE_SHA_NI
  const __m128i shuf_mask =
      _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);

  __m128i tmp = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state_));
  __m128i state1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(state_ + 4));
  tmp = _mm_shuffle_epi32(tmp, 0xB1);
  state1 = _mm_shuffle_epi32(state1, 0x1B);
  __m128i state0 = _mm_alignr_epi8(tmp, state1, 8);
  state1 = _mm_blend_epi16(state1, tmp, 0xF0);

  const __m128i abef_save = state0;
  const __m128i cdgh_save = state1;

  auto rounds4 = [&](__m128i m, int k_idx) noexcept {
    __m128i msg = _mm_add_epi32(
        m, _mm_load_si128(reinterpret_cast<const __m128i*>(kK + k_idx)));
    state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
    msg = _mm_shuffle_epi32(msg, 0x0E);
    state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
  };

  __m128i msg0 = _mm_shuffle_epi8(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 0)), shuf_mask);
  rounds4(msg0, 0);

  __m128i msg1 = _mm_shuffle_epi8(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)), shuf_mask);
  rounds4(msg1, 4);
  msg0 = _mm_sha256msg1_epu32(msg0, msg1);

  __m128i msg2 = _mm_shuffle_epi8(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)), shuf_mask);
  rounds4(msg2, 8);
  msg1 = _mm_sha256msg1_epu32(msg1, msg2);

  __m128i msg3 = _mm_shuffle_epi8(
      _mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)), shuf_mask);
  rounds4(msg3, 12);

  auto step = [&](__m128i& m_cur, __m128i& m_prev1, __m128i& m_prev2,
                  __m128i& m_prev3, int k_idx) noexcept {
    const __m128i t = _mm_alignr_epi8(m_prev3, m_prev2, 4);
    m_cur = _mm_add_epi32(m_cur, t);
    m_cur = _mm_sha256msg2_epu32(m_cur, m_prev3);
    rounds4(m_cur, k_idx);
    m_prev2 = _mm_sha256msg1_epu32(m_prev2, m_prev3);
  };

  step(msg0, msg1, msg2, msg3, 16);
  step(msg1, msg2, msg3, msg0, 20);
  step(msg2, msg3, msg0, msg1, 24);
  step(msg3, msg0, msg1, msg2, 28);
  step(msg0, msg1, msg2, msg3, 32);
  step(msg1, msg2, msg3, msg0, 36);
  step(msg2, msg3, msg0, msg1, 40);
  step(msg3, msg0, msg1, msg2, 44);
  step(msg0, msg1, msg2, msg3, 48);
  step(msg1, msg2, msg3, msg0, 52);

  // Last 8 rounds (56..63): no further message schedule words needed.
  msg2 = _mm_sha256msg2_epu32(_mm_add_epi32(msg2, _mm_alignr_epi8(msg1, msg0, 4)), msg1);
  rounds4(msg2, 56);
  msg3 = _mm_sha256msg2_epu32(_mm_add_epi32(msg3, _mm_alignr_epi8(msg2, msg1, 4)), msg2);
  rounds4(msg3, 60);

  state0 = _mm_add_epi32(state0, abef_save);
  state1 = _mm_add_epi32(state1, cdgh_save);

  tmp = _mm_shuffle_epi32(state0, 0x1B);
  state1 = _mm_shuffle_epi32(state1, 0xB1);
  state0 = _mm_blend_epi16(tmp, state1, 0xF0);
  state1 = _mm_alignr_epi8(state1, tmp, 8);

  _mm_storeu_si128(reinterpret_cast<__m128i*>(state_), state0);
  _mm_storeu_si128(reinterpret_cast<__m128i*>(state_ + 4), state1);
#else
  std::uint32_t w[64];
  for (int i = 0; i < 16; ++i) {
    w[i] = load_be32(block + i * 4);
  }
  for (int i = 16; i < 64; ++i) {
    const std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    const std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  std::uint32_t a = state_[0], b = state_[1], c = state_[2], d = state_[3];
  std::uint32_t e = state_[4], f = state_[5], g = state_[6], h = state_[7];
  for (int i = 0; i < 64; ++i) {
    const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    const std::uint32_t ch = (e & f) ^ (~e & g);
    const std::uint32_t t1 = h + S1 + ch + kK[i] + w[i];
    const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    const std::uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
    const std::uint32_t t2 = S0 + mj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  state_[0] += a;
  state_[1] += b;
  state_[2] += c;
  state_[3] += d;
  state_[4] += e;
  state_[5] += f;
  state_[6] += g;
  state_[7] += h;
#endif
}

void Sha256::update(const void* data, std::size_t len) noexcept {
  const auto* p = static_cast<const std::uint8_t*>(data);
  bit_count_ += static_cast<std::uint64_t>(len) * 8;
  if (buf_len_ > 0 && buf_len_ + len >= sizeof(buf_)) {
    const std::size_t fill = sizeof(buf_) - buf_len_;
    std::memcpy(buf_ + buf_len_, p, fill);
    transform_(buf_);
    p += fill;
    len -= fill;
    buf_len_ = 0;
  }
  while (len >= sizeof(buf_)) {
    transform_(p);
    p += sizeof(buf_);
    len -= sizeof(buf_);
  }
  if (len > 0) {
    std::memcpy(buf_ + buf_len_, p, len);
    buf_len_ += len;
  }
}

std::array<std::uint8_t, 32> Sha256::finalize() noexcept {
  buf_[buf_len_++] = 0x80;
  if (buf_len_ > 56) {
    std::memset(buf_ + buf_len_, 0, 64 - buf_len_);
    transform_(buf_);
    buf_len_ = 0;
  }
  std::memset(buf_ + buf_len_, 0, 56 - buf_len_);
  buf_len_ = 56;
  for (int i = 7; i >= 0; --i) {
    buf_[buf_len_++] = static_cast<std::uint8_t>((bit_count_ >> (i * 8)) & 0xff);
  }
  transform_(buf_);
  std::array<std::uint8_t, 32> out{};
  for (int i = 0; i < 8; ++i) {
    out[i * 4] = static_cast<std::uint8_t>((state_[i] >> 24) & 0xff);
    out[i * 4 + 1] = static_cast<std::uint8_t>((state_[i] >> 16) & 0xff);
    out[i * 4 + 2] = static_cast<std::uint8_t>((state_[i] >> 8) & 0xff);
    out[i * 4 + 3] = static_cast<std::uint8_t>(state_[i] & 0xff);
  }
  return out;
}

std::array<std::uint8_t, 32> Sha256::digest(std::string_view s) noexcept {
  Sha256 h;
  h.update(s.data(), s.size());
  return h.finalize();
}

std::string Sha256::hex(std::string_view s) {
  auto d = digest(s);
  return to_hex(d.data(), d.size());
}

std::string to_hex(const std::uint8_t* data, std::size_t n) {
  std::string out(n * 2, '\0');
  write_hex(data, n, out.data());
  return out;
}

void hmac_sha256_hex_buf(std::string_view key, std::string_view message,
                         char out[64]) noexcept {
  g_hmac_cache.prepare(key);
  Sha256 inner = g_hmac_cache.inner_base;
  inner.update(message.data(), message.size());
  const auto inner_d = inner.finalize();

  Sha256 outer = g_hmac_cache.outer_base;
  outer.update(inner_d.data(), inner_d.size());
  const auto digest = outer.finalize();
  write_hex(digest.data(), digest.size(), out);
}

std::string hmac_sha256_hex(std::string_view key, std::string_view message) {
  std::string out(64, '\0');
  hmac_sha256_hex_buf(key, message, out.data());
  return out;
}

}  // namespace quicktrade::core
