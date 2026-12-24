#pragma once

#include <atomic>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/types.h"
#include "quicktrade/schemas/v1.h"

namespace quicktrade::risk {

class KillSwitch {
 public:
  struct Tunables {
    int floating_loss_trip_bps{7000};
    int daily_loss_trip_bps{7000};
    int ws_blind_mode_after_ms{5000};
  };

  KillSwitch(Tunables t, const core::Clock& clock) : tun_(t), clock_(clock) {}

  bool armed() const { return armed_.load(std::memory_order_acquire); }
  std::string reason() const;

  std::optional<schemas::v1::KillSwitchTripV1> check_floating(
      const account::Account& acct, const account::ChallengeRules& rules);
  std::optional<schemas::v1::KillSwitchTripV1> check_floating_values(
      core::Money equity, core::Money high_water_mark,
      const account::ChallengeRules& rules);
  std::optional<schemas::v1::KillSwitchTripV1> check_daily(
      const account::Account& acct,
      const account::ChallengeRules& rules,
      core::Money daily_snapshot);
  std::optional<schemas::v1::KillSwitchTripV1> check_daily_values(
      core::Money equity,
      const account::ChallengeRules& rules,
      core::Money daily_snapshot);
  std::optional<schemas::v1::KillSwitchTripV1> check_ws_disconnect(
      std::int64_t last_event_ns, std::string_view ws_name);
  std::optional<schemas::v1::KillSwitchTripV1> check_reconcile_divergence(
      int consecutive_divergences);

  std::string reset();
  void force_arm(schemas::v1::KillSwitchReasonV1 r, std::string detail);

 private:
  bool try_arm_(schemas::v1::KillSwitchReasonV1 r, std::string detail);

  Tunables tun_;
  const core::Clock& clock_;
  std::atomic<bool> armed_{false};
  mutable std::mutex reason_mu_;
  schemas::v1::KillSwitchReasonV1 last_reason_{
      schemas::v1::KillSwitchReasonV1::ManualHalt};
  std::string last_detail_;
};

}  // namespace quicktrade::risk
