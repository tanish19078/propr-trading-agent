#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <string>

namespace propr::core {

// Monotonic ULID generator. Thread-safe, lightweight SplitMix64 state.
class Ulid {
 public:
  Ulid();
  explicit Ulid(std::uint64_t seed);

  std::string next();

 private:
  std::uint64_t next_u64_() noexcept;
  static std::string encode_(std::uint64_t ts_ms,
                             const std::array<std::uint8_t, 10>& rand);

  std::mutex mu_;
  std::uint64_t rng_state_{0};
  std::uint64_t last_ts_ms_{0};
  std::array<std::uint8_t, 10> last_rand_{};
};

}  // namespace propr::core
