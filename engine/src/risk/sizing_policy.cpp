#include "quicktrade/risk/sizing_policy.h"

#include <algorithm>

namespace quicktrade::risk {

namespace {
constexpr int kBpsScale = 10000;

core::Money mul_bps(core::Money base, int bps) {
  if (base <= 0 || bps <= 0) return 0;
  // (base * bps) / 10000, with __int128 to avoid overflow on large balances.
  __int128 product = static_cast<__int128>(base) * static_cast<__int128>(bps);
  return static_cast<core::Money>(product / kBpsScale);
}
}  // namespace

core::Money SizingPolicy::max_risk(core::Money equity,
                                   core::Money daily_headroom,
                                   core::Money overall_headroom) const {
  if (equity <= 0) return 0;
  if (daily_headroom <= 0) return 0;
  if (overall_headroom <= 0) return 0;

  const core::Money cap_equity = mul_bps(equity, caps_.max_risk_per_trade_bps);
  const core::Money cap_daily = mul_bps(daily_headroom, caps_.max_daily_headroom_use_bps);
  const core::Money cap_overall =
      mul_bps(overall_headroom, caps_.max_overall_headroom_use_bps);

  return std::min({cap_equity, cap_daily, cap_overall});
}

core::Money SizingPolicy::apply_drawdown_throttle(core::Money base_risk,
                                                  core::Money max_overall_dd,
                                                  core::Money overall_headroom) const {
  if (base_risk <= 0) return 0;
  if (caps_.drawdown_throttle_start_bps <= 0 ||
      caps_.drawdown_min_scale_bps >= kBpsScale ||
      max_overall_dd <= 0) {
    return base_risk;
  }
  const core::Money dd_used = std::clamp<core::Money>(
      max_overall_dd - overall_headroom, 0, max_overall_dd);
  const int used_bps = static_cast<int>(
      (static_cast<__int128>(dd_used) * kBpsScale) / max_overall_dd);
  if (used_bps <= caps_.drawdown_throttle_start_bps) return base_risk;

  const int min_scale = std::clamp(caps_.drawdown_min_scale_bps, 0, kBpsScale);
  const int span = std::max(1, kBpsScale - caps_.drawdown_throttle_start_bps);
  const int progress = std::min(span, used_bps - caps_.drawdown_throttle_start_bps);
  const int scale_bps =
      kBpsScale - static_cast<int>((static_cast<__int128>(kBpsScale - min_scale) * progress) / span);
  return mul_bps(base_risk, std::clamp(scale_bps, min_scale, kBpsScale));
}

core::Qty SizingPolicy::max_qty(core::Money risk_budget,
                                core::Price entry,
                                core::Price stop,
                                int round_trip_cost_bps) const {
  if (risk_budget <= 0) return 0;
  if (entry <= 0 || entry == stop) return 0;

  const core::Price gap = entry > stop ? (entry - stop) : (stop - entry);
  if (gap <= 0) return 0;

  // Include round-trip fee + slippage per unit so tight-stop trades cannot
  // over-leverage and blow past risk_budget on execution drag.
  const core::Price cost_per_unit =
      round_trip_cost_bps > 0
          ? static_cast<core::Price>(
                (static_cast<__int128>(entry) * round_trip_cost_bps) / kBpsScale)
          : 0;
  const __int128 effective_gap =
      static_cast<__int128>(gap) + static_cast<__int128>(cost_per_unit);
  if (effective_gap <= 0) return 0;

  // qty (nano-base) = risk_budget * kNanoPerUnit / effective_gap
  const __int128 num = static_cast<__int128>(risk_budget) * core::kNanoPerUnit;
  __int128 q = num / effective_gap;
  if (q < 0) q = 0;
  return static_cast<core::Qty>(q);
}

}  // namespace quicktrade::risk
