#include "propr/core/ulid.h"

#include <chrono>
#include <cstring>
#include <random>

namespace propr::core {

namespace {
constexpr char kCrockford[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

std::uint64_t now_ms() noexcept {
  using namespace std::chrono;
  return static_cast<std::uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count());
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

  for (std::size_t k = 0; k < count; ++k) {
    if (ts == last_ts_ms_) {
      int i = 9;
      while (i >= 0 && ++last_rand_[static_cast<std::size_t>(i)] == 0) --i;
      if (i < 0) fill_random_(last_rand_);
    } else {
      last_ts_ms_ = ts;
      fill_random_(last_rand_);
    }
    out[k] = encode_(ts, last_rand_);
  }
}

std::string Ulid::encode_(std::uint64_t ts_ms,
                          const std::array<std::uint8_t, 10>& rand) {
  std::string out(26, '0');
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

  __uint128_t r = 0;
  for (auto b : rand) r = (r << 8) | b;
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(10 + i)] =
        kCrockford[static_cast<std::size_t>(r & 0x1F)];
    r >>= 5;
  }
  return out;
}

}  // namespace propr::core
