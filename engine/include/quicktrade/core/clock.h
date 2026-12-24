#pragma once

#include <chrono>
#include <cstdint>

namespace quicktrade::core {

// All time in this codebase is UTC. Period.
class Clock {
 public:
  static constexpr std::int64_t kNsPerSecond = 1'000'000'000LL;
  static constexpr std::int64_t kNsPerDay = 86'400LL * kNsPerSecond;

  virtual ~Clock() = default;

  virtual std::int64_t now_ns() const = 0;

  std::int64_t now_ms() const { return now_ns() / 1'000'000LL; }
  std::int64_t now_s() const { return now_ns() / kNsPerSecond; }

  static constexpr std::int64_t last_utc_midnight_ns(std::int64_t from_ns) noexcept {
    return (from_ns / kNsPerDay) * kNsPerDay;
  }

  static constexpr std::int64_t next_utc_midnight_ns(std::int64_t from_ns) noexcept {
    return last_utc_midnight_ns(from_ns) + kNsPerDay;
  }
};

class SystemClock final : public Clock {
 public:
  std::int64_t now_ns() const override {
    using namespace std::chrono;
    return duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
  }
};

}  // namespace quicktrade::core
