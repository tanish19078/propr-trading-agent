#include "quicktrade/core/ulid.h"

#include <chrono>
#include <cstring>
#include <random>

namespace quicktrade::core {

namespace {
constexpr char kCrockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

std::uint64_t now_ms() noexcept {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
}

inline void encode_ts_prefix(std::uint64_t ts_ms, char out[10]) noexcept {
  out[0] = kCrockford[(ts_ms >> 45) & 0x1F];
  out[1] = kCrockford[(ts_ms >> 40) & 0x1F];
  out[2] = kCrockford[(ts_ms >> 35) & 0x1F];
  out[3] = kCrockford[(ts_ms >> 30) & 0x1F];
  out[4] = kCrockford[(ts_ms >> 25) & 0x1F];
  out[5] = kCrockford[(ts_ms >> 20) & 0x1F];
  out[6] = kCrockford[(ts_ms >> 15) & 0x1F];
  out[7] = kCrockford[(ts_ms >> 10) & 0x1F];
  out[8] = kCrockford[(ts_ms >> 5) & 0x1F];
  out[9] = kCrockford[ts_ms & 0x1F];
}

inline void encode_rand_tail(const std::array<std::uint8_t, 10>& r, char out[16]) noexcept {
  // 80 bits = two 40-bit big-endian lanes -> 8 Crockford Base32 chars each.
  const std::uint64_t hi40 = (static_cast<std::uint64_t>(r[0]) << 32) |
                             (static_cast<std::uint64_t>(r[1]) << 24) |
                             (static_cast<std::uint64_t>(r[2]) << 16) |
                             (static_cast<std::uint64_t>(r[3]) << 8) |
                             static_cast<std::uint64_t>(r[4]);
  const std::uint64_t lo40 = (static_cast<std::uint64_t>(r[5]) << 32) |
                             (static_cast<std::uint64_t>(r[6]) << 24) |
                             (static_cast<std::uint64_t>(r[7]) << 16) |
                             (static_cast<std::uint64_t>(r[8]) << 8) |
                             static_cast<std::uint64_t>(r[9]);
  out[0] = kCrockford[(hi40 >> 35) & 0x1F];
  out[1] = kCrockford[(hi40 >> 30) & 0x1F];
  out[2] = kCrockford[(hi40 >> 25) & 0x1F];
  out[3] = kCrockford[(hi40 >> 20) & 0x1F];
  out[4] = kCrockford[(hi40 >> 15) & 0x1F];
  out[5] = kCrockford[(hi40 >> 10) & 0x1F];
  out[6] = kCrockford[(hi40 >> 5) & 0x1F];
  out[7] = kCrockford[hi40 & 0x1F];

  out[8] = kCrockford[(lo40 >> 35) & 0x1F];
  out[9] = kCrockford[(lo40 >> 30) & 0x1F];
  out[10] = kCrockford[(lo40 >> 25) & 0x1F];
  out[11] = kCrockford[(lo40 >> 20) & 0x1F];
  out[12] = kCrockford[(lo40 >> 15) & 0x1F];
  out[13] = kCrockford[(lo40 >> 10) & 0x1F];
  out[14] = kCrockford[(lo40 >> 5) & 0x1F];
  out[15] = kCrockford[lo40 & 0x1F];
}
}  // namespace

Ulid::Ulid() : Ulid((static_cast<std::uint64_t>(std::random_device{}()) << 32) ^
                    static_cast<std::uint64_t>(std::random_device{}())) {}

Ulid::Ulid(std::uint64_t seed) : rng_state_(seed ^ 0x9E3779B97F4A7C15ULL) {}

std::uint64_t Ulid::next_u64_() noexcept {
  rng_state_ += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = rng_state_;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

void Ulid::fill_random_(std::array<std::uint8_t, 10>& rand) noexcept {
  const std::uint64_t a = next_u64_();
  const std::uint64_t b = next_u64_();
  std::memcpy(rand.data(), &a, 8);
  std::memcpy(rand.data() + 8, &b, 2);
}

std::string Ulid::next() {
  std::string out;
  next_batch(&out, 1);
  return out;
}

void Ulid::next_batch(std::string* out, std::size_t count) {
  if (count == 0) return;
  std::lock_guard<std::mutex> lock(mu_);
  const std::uint64_t ts = now_ms();
  char ts_prefix[10];
  encode_ts_prefix(ts, ts_prefix);

  for (std::size_t k = 0; k < count; ++k) {
    if (ts == last_ts_ms_) {
      int i = 9;
      while (i >= 0 && ++last_rand_[static_cast<std::size_t>(i)] == 0) --i;
      if (i < 0) fill_random_(last_rand_);
    } else {
      last_ts_ms_ = ts;
      fill_random_(last_rand_);
    }
    out[k].resize(26);
    char* dst = out[k].data();
    std::memcpy(dst, ts_prefix, 10);
    encode_rand_tail(last_rand_, dst + 10);
  }
}

std::string Ulid::encode_(std::uint64_t ts_ms,
                          const std::array<std::uint8_t, 10>& rand) {
  std::string out(26, '0');
  encode_ts_prefix(ts_ms, out.data());
  encode_rand_tail(rand, out.data() + 10);
  return out;
}

}  // namespace quicktrade::core
