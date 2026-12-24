#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>

namespace quicktrade::core {

// Monotonic ULID generator. Thread-safe, lightweight SplitMix64 state,
// with single-lock batch generation for multi-ID order brackets.
class Ulid {
 public:
  Ulid();
  explicit Ulid(std::uint64_t seed);

  std::string next();
  void next_batch(std::string* out, std::size_t count);

 private:
  std::uint64_t next_u64_() noexcept;
  void fill_random_(std::array<std::uint8_t, 10>& rand) noexcept;
  static std::string encode_(std::uint64_t ts_ms,
                             const std::array<std::uint8_t, 10>& rand);

  std::mutex mu_;
  std::uint64_t rng_state_{0};
  std::uint64_t last_ts_ms_{0};
  std::array<std::uint8_t, 10> last_rand_{};
};

}  // namespace quicktrade::core
