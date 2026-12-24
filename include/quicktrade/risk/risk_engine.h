#pragma once

#include <string>
#include <string_view>

#include "quicktrade/account/account.h"
#include "quicktrade/account/challenge_rules.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/core/ulid.h"
#include "quicktrade/risk/kill_switch.h"
#include "quicktrade/risk/leverage_cap.h"
#include "quicktrade/risk/rate_limiter.h"
#include "quicktrade/risk/sizing_policy.h"
#include "quicktrade/schemas/v1.h"

namespace quicktrade::risk {

class RiskEngine {
 public:
  struct Config {
    int max_slippage_bps{20};
    int command_ttl_ms{5000};
    bool allow_position_stacking{false};
    int round_trip_cost_bps{0};  // estimated round-trip fee + slippage bps for sizing
  };

  RiskEngine(const account::Account& account,
             const account::ChallengeRules& rules,
             const app::StateMachine& sm,
             KillSwitch& kill,
             RateLimiter& rate,
             LeverageCap leverage,
             SizingPolicy sizing,
             core::Ulid& ulid,
             const core::Clock& clock,
             std::string_view hmac_secret,
             Config cfg);

  RiskEngine(const account::Account& account,
             const account::ChallengeRules& rules,
             const app::StateMachine& sm,
             KillSwitch& kill,
             RateLimiter& rate,
             LeverageCap leverage,
             SizingPolicy sizing,
             core::Ulid& ulid,
             const core::Clock& clock,
             std::string_view hmac_secret)
      : RiskEngine(account, rules, sm, kill, rate, leverage, sizing, ulid, clock,
                   hmac_secret, Config{}) {}

  void set_daily_snapshot(core::Money equity) { daily_snapshot_ = equity; }
  core::Money daily_snapshot() const { return daily_snapshot_; }

  schemas::v1::RiskDecisionV1 evaluate(const schemas::v1::IntentV1& intent);

 private:
  schemas::v1::OrderCommandV1 build_signed_command_(
      const schemas::v1::IntentV1& intent, core::Qty final_qty, core::Nanos now_ns);

  const account::Account& account_;
  const account::ChallengeRules& rules_;
  const app::StateMachine& sm_;
  KillSwitch& kill_;
  RateLimiter& rate_;
  LeverageCap leverage_;
  SizingPolicy sizing_;
  core::Ulid& ulid_;
  const core::Clock& clock_;
  std::string hmac_secret_;
  Config cfg_;
  core::Money daily_snapshot_{0};
};

}  // namespace quicktrade::risk
