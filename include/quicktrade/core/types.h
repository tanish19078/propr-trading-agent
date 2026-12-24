#pragma once

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

namespace quicktrade::core {

// All money values are int64 in micro-USDC (1 USDC = 1'000'000). Never floats.
using Money = std::int64_t;
inline constexpr Money kMicroPerUnit = 1'000'000;

inline constexpr Money usdc(double whole) noexcept {
  return static_cast<Money>(whole * kMicroPerUnit);
}

// All prices are int64 in micro-units of quote per base (1.0 USDC/BTC = 1'000'000).
using Price = std::int64_t;

// Quantities are int64 in nano-units of the base asset (1 BTC = 1'000'000'000).
using Qty = std::int64_t;
inline constexpr Qty kNanoPerUnit = 1'000'000'000;

// Compute notional in micro-USDC from (price micro-USDC/base) * (qty nano-base).
// Uses fast 64-bit magic-multiply division whenever p * q fits in uint64_t, with
// exact __int128 fallback for arbitrarily large notionals.
inline constexpr Money notional(Price p, Qty q) noexcept {
  if (p >= 0 && q >= 0) [[likely]] {
    const unsigned __int128 prod =
        static_cast<unsigned __int128>(static_cast<std::uint64_t>(p)) *
        static_cast<unsigned __int128>(static_cast<std::uint64_t>(q));
    if (prod <= static_cast<unsigned __int128>(std::numeric_limits<std::uint64_t>::max()))
        [[likely]] {
      return static_cast<Money>(static_cast<std::uint64_t>(prod) /
                                static_cast<std::uint64_t>(kNanoPerUnit));
    }
    return static_cast<Money>(prod / static_cast<std::uint64_t>(kNanoPerUnit));
  }
  return static_cast<Money>((static_cast<__int128>(p) * static_cast<__int128>(q)) /
                            kNanoPerUnit);
}

// Wall-clock instant as nanoseconds since Unix epoch UTC.
using Nanos = std::int64_t;

enum class PositionSide { Long, Short };

struct PositionId {
  std::string value;
  bool operator==(const PositionId&) const = default;
};

struct AccountId {
  std::string value;
  bool operator==(const AccountId&) const = default;
};

struct Asset {
  std::string base;  // "BTC", "ETH", etc.
  bool operator==(const Asset&) const = default;
};

inline constexpr std::string_view to_string(PositionSide s) noexcept {
  return s == PositionSide::Long ? "long" : "short";
}

}  // namespace quicktrade::core
