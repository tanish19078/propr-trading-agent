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
    int round_trip_cost_bps{0};     // estimated round-trip fee + slippage bps for sizing
    int max_open_positions{0};         // 0 = unlimited concurrent portfolio positions
    int max_portfolio_open_risk_bps{0}; // 0 = unlimited; e.g. 2000 = 20% of overall headroom total open heat
    int loss_streak_trigger{0};        // 0 = disabled; N consecutive losses activates cooldown
    int loss_streak_cooldown_s{0};     // seconds to block new entries after loss streak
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

  // Feed closed-trade outcomes into the loss-streak cooldown guardrail.
  void record_trade_outcome(bool won, core::Nanos at_ns) noexcept;
  // Restore persisted loss-streak & cooldown timer from WAL on process restart.
  void restore_loss_streak(int consecutive_losses, core::Nanos last_loss_ns) noexcept {
    consecutive_losses_ = consecutive_losses > 0 ? consecutive_losses : 0;
    if (cfg_.loss_streak_trigger > 0 && cfg_.loss_streak_cooldown_s > 0 &&
        consecutive_losses_ >= cfg_.loss_streak_trigger && last_loss_ns > 0) {
      cooldown_until_ns_ =
          last_loss_ns + static_cast<core::Nanos>(cfg_.loss_streak_cooldown_s) * 1'000'000'000LL;
    }
  }
  int consecutive_losses() const noexcept { return consecutive_losses_; }
  bool in_cooldown(core::Nanos now_ns) const noexcept {
    return cooldown_until_ns_ > 0 && now_ns < cooldown_until_ns_;
  }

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
  int consecutive_losses_{0};
  core::Nanos cooldown_until_ns_{0};
};

}  // namespace quicktrade::risk
