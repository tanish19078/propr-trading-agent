#include "quicktrade/risk/kill_switch.h"

#include <algorithm>
#include <utility>

namespace quicktrade::risk {

namespace {
using schemas::v1::KillSwitchReasonV1;
using schemas::v1::KillSwitchTripV1;

constexpr int kBpsScale = 10000;

int consumed_bps(core::Money consumed, core::Money total) noexcept {
  if (total <= 0 || consumed <= 0) return 0;
  __int128 v = static_cast<__int128>(consumed) * kBpsScale / static_cast<__int128>(total);
  if (v > kBpsScale) v = kBpsScale;
  return static_cast<int>(v);
}

const char* reason_string(KillSwitchReasonV1 r) noexcept {
  switch (r) {
    case KillSwitchReasonV1::FloatingLossExceeded: return "floating_loss";
    case KillSwitchReasonV1::DailyLossExceeded: return "daily_loss";
    case KillSwitchReasonV1::WsDisconnected: return "ws_disconnect";
    case KillSwitchReasonV1::ReconcileDivergence: return "reconcile_divergence";
    case KillSwitchReasonV1::ManualHalt: return "manual_halt";
  }
  return "unknown";
}
}  // namespace

std::string KillSwitch::reason() const {
  std::lock_guard<std::mutex> g(reason_mu_);
  return std::string(reason_string(last_reason_)) +
         (last_detail_.empty() ? std::string{} : ":" + last_detail_);
}

bool KillSwitch::try_arm_(KillSwitchReasonV1 r, std::string detail) {
  bool expected = false;
  if (!armed_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    return false;
  }
  std::lock_guard<std::mutex> g(reason_mu_);
  last_reason_ = r;
  last_detail_ = std::move(detail);
  return true;
}

std::optional<KillSwitchTripV1> KillSwitch::check_floating_values(
    core::Money equity,
    core::Money high_water_mark,
    const account::ChallengeRules& rules) {
  if (armed() || rules.max_overall_dd_abs <= 0 || high_water_mark <= 0) {
    return std::nullopt;
  }
  const core::Money consumed = high_water_mark - equity;
  if (consumed <= 0) return std::nullopt;
  if (consumed_bps(consumed, rules.max_overall_dd_abs) < tun_.floating_loss_trip_bps) {
    return std::nullopt;
  }
  std::string detail =
      "consumed=" + std::to_string(consumed) + "/" + std::to_string(rules.max_overall_dd_abs);
  if (!try_arm_(KillSwitchReasonV1::FloatingLossExceeded, detail)) {
    return std::nullopt;
  }
  KillSwitchTripV1 t;
  t.reason = KillSwitchReasonV1::FloatingLossExceeded;
  t.detail = std::move(detail);
  t.equity_at_trip_micro = equity;
  t.headroom_at_trip_micro = std::max<core::Money>(rules.max_overall_dd_abs - consumed, 0);
  t.at_ns = clock_.now_ns();
  return t;
}

std::optional<KillSwitchTripV1> KillSwitch::check_floating(
    const account::Account& acct, const account::ChallengeRules& rules) {
  if (armed() || rules.max_overall_dd_abs <= 0) return std::nullopt;
  const auto m = acct.fast_metrics();
  return check_floating_values(m.equity, m.high_water_mark, rules);
}

std::optional<KillSwitchTripV1> KillSwitch::check_daily_values(
    core::Money equity,
    const account::ChallengeRules& rules,
    core::Money daily_snapshot) {
  if (armed() || rules.max_daily_loss_abs <= 0) return std::nullopt;
  const core::Money consumed = daily_snapshot - equity;
  if (consumed <= 0) return std::nullopt;
  if (consumed_bps(consumed, rules.max_daily_loss_abs) < tun_.daily_loss_trip_bps) {
    return std::nullopt;
  }
  std::string detail =
      "consumed=" + std::to_string(consumed) + "/" + std::to_string(rules.max_daily_loss_abs);
  if (!try_arm_(KillSwitchReasonV1::DailyLossExceeded, detail)) {
    return std::nullopt;
  }
  KillSwitchTripV1 t;
  t.reason = KillSwitchReasonV1::DailyLossExceeded;
  t.detail = std::move(detail);
  t.equity_at_trip_micro = equity;
  t.headroom_at_trip_micro = std::max<core::Money>(rules.max_daily_loss_abs - consumed, 0);
  t.at_ns = clock_.now_ns();
  return t;
}

std::optional<KillSwitchTripV1> KillSwitch::check_daily(
    const account::Account& acct,
    const account::ChallengeRules& rules,
    core::Money daily_snapshot) {
  if (armed() || rules.max_daily_loss_abs <= 0) return std::nullopt;
  return check_daily_values(acct.equity(), rules, daily_snapshot);
}

std::optional<KillSwitchTripV1> KillSwitch::check_ws_disconnect(
    std::int64_t last_event_ns, std::string_view ws_name) {
  if (armed() || last_event_ns <= 0) return std::nullopt;
  const std::int64_t now = clock_.now_ns();
  const std::int64_t gap_ms = (now - last_event_ns) / 1'000'000;
  if (gap_ms < tun_.ws_blind_mode_after_ms) return std::nullopt;
  std::string detail = std::string(ws_name) + " silent for " + std::to_string(gap_ms) + "ms";
  if (!try_arm_(KillSwitchReasonV1::WsDisconnected, detail)) {
    return std::nullopt;
  }
  KillSwitchTripV1 t;
  t.reason = KillSwitchReasonV1::WsDisconnected;
  t.detail = std::move(detail);
  t.at_ns = now;
  return t;
}

std::optional<KillSwitchTripV1> KillSwitch::check_reconcile_divergence(
    int consecutive_divergences) {
  if (armed() || consecutive_divergences < 3) return std::nullopt;
  std::string detail = "consecutive=" + std::to_string(consecutive_divergences);
  if (!try_arm_(KillSwitchReasonV1::ReconcileDivergence, detail)) {
    return std::nullopt;
  }
  KillSwitchTripV1 t;
  t.reason = KillSwitchReasonV1::ReconcileDivergence;
  t.detail = std::move(detail);
  t.at_ns = clock_.now_ns();
  return t;
}

std::string KillSwitch::reset() {
  std::lock_guard<std::mutex> g(reason_mu_);
  armed_.store(false, std::memory_order_release);
  std::string prev = std::string(reason_string(last_reason_));
  last_detail_.clear();
  last_reason_ = KillSwitchReasonV1::ManualHalt;
  return prev;
}

void KillSwitch::force_arm(KillSwitchReasonV1 r, std::string detail) {
  try_arm_(r, std::move(detail));
}

}  // namespace quicktrade::risk
