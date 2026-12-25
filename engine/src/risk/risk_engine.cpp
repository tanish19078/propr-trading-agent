#include "quicktrade/risk/risk_engine.h"

#include <algorithm>

#include "quicktrade/schemas/sign.h"

namespace quicktrade::risk {

namespace {
using schemas::v1::IntentKindV1;
using schemas::v1::IntentV1;
using schemas::v1::OrderCommandV1;
using schemas::v1::RiskDecisionV1;
using schemas::v1::RiskOutcomeV1;
using schemas::v1::RiskReasonV1;

constexpr bool is_entry(IntentKindV1 k) noexcept {
  return k == IntentKindV1::OpenLong || k == IntentKindV1::OpenShort;
}
constexpr bool is_flatten_class(IntentKindV1 k) noexcept {
  return k == IntentKindV1::CancelAll || k == IntentKindV1::Flatten;
}
}  // namespace

RiskEngine::RiskEngine(const account::Account& account,
                       const account::ChallengeRules& rules,
                       const app::StateMachine& sm,
                       KillSwitch& kill,
                       RateLimiter& rate,
                       LeverageCap leverage,
                       SizingPolicy sizing,
                       core::Ulid& ulid,
                       const core::Clock& clock,
                       std::string_view hmac_secret,
                       Config cfg)
    : account_(account),
      rules_(rules),
      sm_(sm),
      kill_(kill),
      rate_(rate),
      leverage_(leverage),
      sizing_(sizing),
      ulid_(ulid),
      clock_(clock),
      hmac_secret_(hmac_secret),
      cfg_(cfg) {}

void RiskEngine::record_trade_outcome(bool won, core::Nanos at_ns) noexcept {
  if (won) {
    consecutive_losses_ = 0;
    cooldown_until_ns_ = 0;
    return;
  }
  ++consecutive_losses_;
  if (cfg_.loss_streak_trigger > 0 && cfg_.loss_streak_cooldown_s > 0 &&
      consecutive_losses_ >= cfg_.loss_streak_trigger) {
    cooldown_until_ns_ =
        at_ns + static_cast<core::Nanos>(cfg_.loss_streak_cooldown_s) * 1'000'000'000LL;
  }
}

OrderCommandV1 RiskEngine::build_signed_command_(const IntentV1& intent,
                                                 core::Qty final_qty,
                                                 core::Nanos now_ns) {
  const bool has_stop = intent.stop_loss_price_micro.has_value();
  const bool has_tp = intent.take_profit_price_micro.has_value();
  const std::size_t id_count = 3 + (has_stop ? 1 : 0) + (has_tp ? 1 : 0);
  std::string ids[5];
  ulid_.next_batch(ids, id_count);

  OrderCommandV1 c;
  c.command_uuid = std::move(ids[0]);
  c.intent_uuid = intent.intent_uuid.empty() ? c.command_uuid : intent.intent_uuid;
  c.order_group_id = std::move(ids[1]);
  c.entry_intent_id = std::move(ids[2]);
  std::size_t idx = 3;
  if (has_stop) c.stop_intent_id = std::move(ids[idx++]);
  if (has_tp) c.tp_intent_id = std::move(ids[idx++]);
  c.asset_base = intent.asset_base;
  const bool is_long = intent.kind == IntentKindV1::OpenLong;
  c.entry_side = is_long ? "buy" : "sell";
  c.position_side = is_long ? "long" : "short";
  c.quantity_nano = final_qty;
  const __int128 buf = (static_cast<__int128>(intent.suggested_entry_price_micro) *
                        static_cast<__int128>(cfg_.max_slippage_bps)) /
                       10000;
  c.entry_limit_price_micro = is_long
                                  ? static_cast<core::Price>(
                                        intent.suggested_entry_price_micro + buf)
                                  : static_cast<core::Price>(
                                        intent.suggested_entry_price_micro - buf);
  c.stop_trigger_price_micro = intent.stop_loss_price_micro;
  c.tp_price_micro = intent.take_profit_price_micro;
  c.expected_position_delta_micro =
      core::notional(c.entry_limit_price_micro, c.quantity_nano);
  c.max_slippage_bps = cfg_.max_slippage_bps;
  c.issued_at_ns = now_ns;
  c.expires_at_ns =
      now_ns + static_cast<core::Nanos>(cfg_.command_ttl_ms) * 1'000'000LL;
  schemas::sign_in_place(c, hmac_secret_);
  return c;
}

RiskDecisionV1 RiskEngine::evaluate(const IntentV1& intent) {
  const core::Nanos now_ns = clock_.now_ns();
  RiskDecisionV1 d;
  d.intent_uuid = intent.intent_uuid;
  d.decided_at_ns = now_ns;
  d.outcome = RiskOutcomeV1::Reject;

  const bool flatten_class = is_flatten_class(intent.kind);
  if (flatten_class ? !sm_.allows_flatten() : !sm_.allows_new_entries()) {
    d.reason = RiskReasonV1::StateNotLive;
    d.detail = std::string("state=") + app::to_string(sm_.state());
    return d;
  }

  if (kill_.armed() && !flatten_class) {
    d.reason = RiskReasonV1::KillSwitchArmed;
    d.detail = kill_.reason();
    return d;
  }

  const auto rate_class =
      flatten_class ? RateLimiter::Class::Reserved : RateLimiter::Class::Normal;
  if (!rate_.try_take(rate_class)) {
    d.reason = RiskReasonV1::RateLimited;
    return d;
  }

  if (!is_entry(intent.kind)) {
    d.outcome = RiskOutcomeV1::Approve;
    d.reason = RiskReasonV1::Approved;
    return d;
  }

  if (in_cooldown(now_ns)) {
    d.reason = RiskReasonV1::CooldownActive;
    d.detail = "loss_streak=" + std::to_string(consecutive_losses_);
    return d;
  }

  // Validate entry & stop-loss geometry (stop must lie on the loss side of entry).
  // quantity_nano == 0 delegates full volatility-normalized sizing to RiskEngine.
  if (intent.asset_base.empty() || intent.quantity_nano < 0 ||
      intent.suggested_entry_price_micro <= 0 ||
      !intent.stop_loss_price_micro.has_value() || *intent.stop_loss_price_micro <= 0) {
    d.reason = RiskReasonV1::InvalidIntent;
    return d;
  }
  const bool is_long = intent.kind == IntentKindV1::OpenLong;
  const core::Price entry_px = intent.suggested_entry_price_micro;
  const core::Price stop_px = *intent.stop_loss_price_micro;
  if (is_long ? (stop_px >= entry_px) : (stop_px <= entry_px)) {
    d.reason = RiskReasonV1::InvalidIntent;
    d.detail = "stop_on_wrong_side";
    return d;
  }

  if (!cfg_.allow_position_stacking && account_.has_open_position(intent.asset_base)) {
    d.reason = RiskReasonV1::InvalidIntent;
    d.detail = "position_already_open";
    return d;
  }

  // Single consistent snapshot read of account metrics.
  const auto snap = account_.snapshot();
  if (cfg_.max_open_positions > 0 &&
      static_cast<int>(snap.open_positions) >= cfg_.max_open_positions) {
    d.reason = RiskReasonV1::MaxPositionsReached;
    d.detail = "max_open_positions=" + std::to_string(cfg_.max_open_positions);
    return d;
  }

  const core::Money overall_headroom =
      std::max<core::Money>(snap.equity - rules_.dd_floor_from(snap.high_water_mark), 0);
  const core::Money daily_headroom =
      daily_snapshot_ > 0
          ? std::max<core::Money>(snap.equity - rules_.daily_floor_from(daily_snapshot_), 0)
          : overall_headroom;
  const core::Money base_risk_budget =
      sizing_.max_risk(snap.equity, daily_headroom, overall_headroom);
  core::Money risk_budget = sizing_.apply_drawdown_throttle(
      base_risk_budget, rules_.max_overall_dd_abs, overall_headroom);
  if (cfg_.max_portfolio_open_risk_bps > 0) {
    const core::Money max_port_risk = static_cast<core::Money>(
        (static_cast<__int128>(overall_headroom) * cfg_.max_portfolio_open_risk_bps) / 10000);
    const core::Money rem_port_risk = max_port_risk - snap.total_open_risk_micro;
    if (rem_port_risk <= 0) {
      d.reason = RiskReasonV1::PortfolioRiskExceeded;
      d.detail = "open_heat=" + std::to_string(snap.total_open_risk_micro);
      return d;
    }
    risk_budget = std::min(risk_budget, rem_port_risk);
  }
  if (risk_budget <= 0) {
    d.reason = RiskReasonV1::SizeClampedToZero;
    return d;
  }
  const core::Qty max_qty =
      sizing_.max_qty(risk_budget, entry_px, stop_px, cfg_.round_trip_cost_bps);
  if (max_qty <= 0) {
    d.reason = RiskReasonV1::SizeClampedToZero;
    return d;
  }

  const core::Asset asset{intent.asset_base};
  const int max_lev = std::max(leverage_.max_for(asset), 1);
  core::Qty final_qty = 0;
  if (intent.quantity_nano == 0) {
    // RiskEngine-owned dynamic sizing: clamp risk-derived qty by remaining portfolio
    // leverage headroom and free margin in exact 128-bit integer math (truncate down).
    const __int128 max_port_ntl = static_cast<__int128>(snap.equity) * max_lev;
    const __int128 rem_lev_ntl = max_port_ntl - static_cast<__int128>(snap.total_exposure_notional);
    if (rem_lev_ntl <= 0) {
      d.reason = RiskReasonV1::LeverageExceeded;
      return d;
    }
    const __int128 max_margin_ntl = static_cast<__int128>(snap.free_margin) * max_lev;
    if (max_margin_ntl <= 0) {
      d.reason = RiskReasonV1::MarginInsufficient;
      return d;
    }
    const __int128 cap_ntl = std::min(rem_lev_ntl, max_margin_ntl);
    const __int128 cap_qty_128 = (cap_ntl * core::kNanoPerUnit) / entry_px;
    const core::Qty cap_qty =
        cap_qty_128 > 0 ? static_cast<core::Qty>(cap_qty_128) : 0;
    final_qty = std::min(max_qty, cap_qty);
    if (final_qty <= 0) {
      d.reason = RiskReasonV1::SizeClampedToZero;
      return d;
    }
  } else {
    final_qty = std::min(intent.quantity_nano, max_qty);
  }

  // Leverage cap across total portfolio exposure + new order notional.
  const core::Money order_notional = core::notional(entry_px, final_qty);
  if (!leverage_.permits(asset, snap.total_exposure_notional + order_notional, snap.equity)) {
    d.reason = RiskReasonV1::LeverageExceeded;
    return d;
  }

  // Free margin check.
  const core::Money required_margin = order_notional / max_lev;
  if (snap.free_margin < required_margin) {
    d.reason = RiskReasonV1::MarginInsufficient;
    return d;
  }

  d.outcome = (intent.quantity_nano > 0 && final_qty < intent.quantity_nano)
                  ? RiskOutcomeV1::Resize
                  : RiskOutcomeV1::Approve;
  d.reason = RiskReasonV1::Approved;
  d.command = build_signed_command_(intent, final_qty, now_ns);
  if (d.intent_uuid.empty()) d.intent_uuid = d.command->intent_uuid;
  return d;
}

}  // namespace quicktrade::risk
