// schemas/v1.h - the SINGLE canonical event, wire, and journal format.
//
// All money/price fields are int64 micro-units (1e-6).
// All quantities are int64 nano-units (1e-9).
// All timestamps are int64 nanoseconds since epoch UTC.

#pragma once

#include <nlohmann/json.hpp>

#include <optional>
#include <string>
#include <utility>

#include "propr/core/types.h"

namespace propr::schemas::v1 {

constexpr int kVersion = 1;

enum class IntentKindV1 { OpenLong, OpenShort, ClosePosition, CancelAll, Flatten };
enum class RiskOutcomeV1 { Approve, Resize, Reject };
enum class RiskReasonV1 {
  Approved,
  StateNotLive,
  KillSwitchArmed,
  RateLimited,
  LeverageExceeded,
  MarginInsufficient,
  SizeClampedToZero,
  InvalidIntent,
};
enum class ExecutionStatusV1 {
  Accepted,
  RejectedExpired,
  RejectedBadHmac,
  RejectedNotLive,
  Filled,
  PartiallyFilled,
  Cancelled,
  NetworkError,
};
enum class PositionStatusV1 {
  Opened,
  Updated,
  Closed,
  Liquidated,
  TakeProfitHit,
  StopLossHit,
};
enum class KillSwitchReasonV1 {
  FloatingLossExceeded,
  DailyLossExceeded,
  WsDisconnected,
  ReconcileDivergence,
  ManualHalt,
};
enum class ReconcileFieldV1 { Balance, Positions, OpenOrders };

NLOHMANN_JSON_SERIALIZE_ENUM(IntentKindV1,
    {{IntentKindV1::OpenLong, "open_long"}, {IntentKindV1::OpenShort, "open_short"},
     {IntentKindV1::ClosePosition, "close_position"}, {IntentKindV1::CancelAll, "cancel_all"},
     {IntentKindV1::Flatten, "flatten"}})
NLOHMANN_JSON_SERIALIZE_ENUM(RiskOutcomeV1,
    {{RiskOutcomeV1::Approve, "approve"}, {RiskOutcomeV1::Resize, "resize"},
     {RiskOutcomeV1::Reject, "reject"}})
NLOHMANN_JSON_SERIALIZE_ENUM(RiskReasonV1,
    {{RiskReasonV1::Approved, "approved"}, {RiskReasonV1::StateNotLive, "state_not_live"},
     {RiskReasonV1::KillSwitchArmed, "kill_switch_armed"}, {RiskReasonV1::RateLimited, "rate_limited"},
     {RiskReasonV1::LeverageExceeded, "leverage_exceeded"}, {RiskReasonV1::MarginInsufficient, "margin_insufficient"},
     {RiskReasonV1::SizeClampedToZero, "size_clamped_to_zero"}, {RiskReasonV1::InvalidIntent, "invalid_intent"}})
NLOHMANN_JSON_SERIALIZE_ENUM(ExecutionStatusV1,
    {{ExecutionStatusV1::Accepted, "accepted"}, {ExecutionStatusV1::RejectedExpired, "rejected_expired"},
     {ExecutionStatusV1::RejectedBadHmac, "rejected_bad_hmac"}, {ExecutionStatusV1::RejectedNotLive, "rejected_not_live"},
     {ExecutionStatusV1::Filled, "filled"}, {ExecutionStatusV1::PartiallyFilled, "partially_filled"},
     {ExecutionStatusV1::Cancelled, "cancelled"}, {ExecutionStatusV1::NetworkError, "network_error"}})
NLOHMANN_JSON_SERIALIZE_ENUM(PositionStatusV1,
    {{PositionStatusV1::Opened, "opened"}, {PositionStatusV1::Updated, "updated"},
     {PositionStatusV1::Closed, "closed"}, {PositionStatusV1::Liquidated, "liquidated"},
     {PositionStatusV1::TakeProfitHit, "tp_hit"}, {PositionStatusV1::StopLossHit, "sl_hit"}})
NLOHMANN_JSON_SERIALIZE_ENUM(KillSwitchReasonV1,
    {{KillSwitchReasonV1::FloatingLossExceeded, "floating_loss"}, {KillSwitchReasonV1::DailyLossExceeded, "daily_loss"},
     {KillSwitchReasonV1::WsDisconnected, "ws_disconnected"}, {KillSwitchReasonV1::ReconcileDivergence, "reconcile_divergence"},
     {KillSwitchReasonV1::ManualHalt, "manual_halt"}})
NLOHMANN_JSON_SERIALIZE_ENUM(ReconcileFieldV1,
    {{ReconcileFieldV1::Balance, "balance"}, {ReconcileFieldV1::Positions, "positions"},
     {ReconcileFieldV1::OpenOrders, "open_orders"}})

struct TickV1 {
  int v{kVersion};
  std::string base;
  core::Price mark_micro{0};
  core::Price bid_micro{0};
  core::Price ask_micro{0};
  core::Nanos at_ns{0};
};

struct AccountSnapshotV1 {
  int v{kVersion};
  std::string account_id;
  std::string source;
  core::Money balance_micro{0};
  core::Money total_unrealized_pnl_micro{0};
  core::Money isolated_position_margin_micro{0};
  core::Money cross_position_margin_micro{0};
  core::Money high_water_mark_micro{0};
  bool has_balance{false}, has_upnl{false}, has_iso{false}, has_xpm{false}, has_hwm{false};
  core::Nanos at_ns{0};
};

struct IntentV1 {
  int v{kVersion};
  std::string intent_uuid;
  std::string strategy_name;
  IntentKindV1 kind{IntentKindV1::OpenLong};
  std::string asset_base;
  core::Qty quantity_nano{0};
  core::Price suggested_entry_price_micro{0};
  std::optional<core::Price> stop_loss_price_micro;
  std::optional<core::Price> take_profit_price_micro;
  core::Money risk_at_stop_micro{0};
  core::Nanos emitted_at_ns{0};
};

struct OrderCommandV1 {
  int v{kVersion};
  std::string command_uuid;
  std::string intent_uuid;
  std::string order_group_id;
  std::string entry_intent_id;
  std::optional<std::string> stop_intent_id;
  std::optional<std::string> tp_intent_id;
  std::string asset_base;
  std::string entry_side;     // "buy" | "sell"
  std::string position_side;  // "long" | "short"
  core::Qty quantity_nano{0};
  core::Price entry_limit_price_micro{0};
  std::optional<core::Price> stop_trigger_price_micro;
  std::optional<core::Price> tp_price_micro;
  core::Money expected_position_delta_micro{0};
  int max_slippage_bps{0};
  core::Nanos issued_at_ns{0};
  core::Nanos expires_at_ns{0};
  std::string hmac_hex;
};

struct RiskDecisionV1 {
  int v{kVersion};
  std::string intent_uuid;
  RiskOutcomeV1 outcome{RiskOutcomeV1::Reject};
  RiskReasonV1 reason{RiskReasonV1::InvalidIntent};
  std::string detail;
  std::optional<OrderCommandV1> command;
  core::Nanos decided_at_ns{0};
};

struct ExecutionReportV1 {
  int v{kVersion};
  std::string command_uuid;
  std::string intent_uuid;
  ExecutionStatusV1 status{ExecutionStatusV1::NetworkError};
  std::string detail;
  core::Qty filled_quantity_nano{0};
  core::Price average_fill_price_micro{0};
  core::Money fee_micro{0};
  core::Nanos at_ns{0};
};

struct FillV1 {
  int v{kVersion};
  std::string trade_id;
  std::string order_id;
  std::string position_id;
  std::string asset_base;
  std::string side;
  core::Qty quantity_nano{0};
  core::Price price_micro{0};
  core::Price mark_price_at_order_micro{0};
  core::Money fee_micro{0};
  core::Money slippage_micro{0};
  core::Nanos at_ns{0};
};

struct PositionUpdateV1 {
  int v{kVersion};
  std::string position_id;
  std::string asset_base;
  std::string position_side;
  core::Qty quantity_nano{0};
  core::Price entry_price_micro{0};
  core::Price mark_price_micro{0};
  core::Money unrealized_pnl_micro{0};
  core::Money realized_pnl_micro{0};
  core::Money margin_used_micro{0};
  PositionStatusV1 status{PositionStatusV1::Opened};
  core::Nanos at_ns{0};
};

struct KillSwitchTripV1 {
  using Reason = KillSwitchReasonV1;
  int v{kVersion};
  KillSwitchReasonV1 reason{KillSwitchReasonV1::ManualHalt};
  std::string detail;
  core::Money equity_at_trip_micro{0};
  core::Money headroom_at_trip_micro{0};
  core::Nanos at_ns{0};
};

struct ReconcileDivergenceV1 {
  int v{kVersion};
  ReconcileFieldV1 field{ReconcileFieldV1::Balance};
  std::string detail;
  core::Nanos at_ns{0};
};

struct DailyResetV1 {
  int v{kVersion};
  core::Money equity_snapshot_micro{0};
  core::Nanos boundary_ns{0};
};

struct WsStatusV1 {
  int v{kVersion};
  std::string ws_name;
  bool connected{false};
  core::Nanos at_ns{0};
};

namespace detail {
template <typename T>
void jget(const nlohmann::json& j, const char* key, T& target, T def = T{}) {
  const auto it = j.find(key);
  if (it != j.end() && !it->is_null()) it->get_to(target);
  else target = std::move(def);
}

template <typename T>
void jopt(const nlohmann::json& j, const char* key, std::optional<T>& target) {
  const auto it = j.find(key);
  if (it != j.end() && !it->is_null()) target = it->get<T>();
  else target.reset();
}
}  // namespace detail

#define PROPR_G(k, f) detail::jget(j, k, x.f)
#define PROPR_GD(k, f, d) detail::jget(j, k, x.f, d)
#define PROPR_O(k, f) detail::jopt(j, k, x.f)
#define PROPR_PO(k, f) do { if (x.f) j[k] = *x.f; } while (0)

inline void to_json(nlohmann::json& j, const TickV1& x) {
  j = {{"v", x.v}, {"base", x.base}, {"mark", x.mark_micro},
       {"bid", x.bid_micro}, {"ask", x.ask_micro}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, TickV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("base", base); PROPR_G("mark", mark_micro);
  PROPR_G("bid", bid_micro); PROPR_G("ask", ask_micro); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const AccountSnapshotV1& x) {
  j = {{"v", x.v}, {"account_id", x.account_id}, {"source", x.source},
       {"balance", x.balance_micro}, {"upnl", x.total_unrealized_pnl_micro},
       {"iso_margin", x.isolated_position_margin_micro},
       {"cross_margin", x.cross_position_margin_micro}, {"hwm", x.high_water_mark_micro},
       {"has_balance", x.has_balance}, {"has_upnl", x.has_upnl}, {"has_iso", x.has_iso},
       {"has_xpm", x.has_xpm}, {"has_hwm", x.has_hwm}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, AccountSnapshotV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("account_id", account_id); PROPR_G("source", source);
  PROPR_G("balance", balance_micro); PROPR_G("upnl", total_unrealized_pnl_micro);
  PROPR_G("iso_margin", isolated_position_margin_micro);
  PROPR_G("cross_margin", cross_position_margin_micro); PROPR_G("hwm", high_water_mark_micro);
  PROPR_G("has_balance", has_balance); PROPR_G("has_upnl", has_upnl); PROPR_G("has_iso", has_iso);
  PROPR_G("has_xpm", has_xpm); PROPR_G("has_hwm", has_hwm); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const IntentV1& x) {
  j = {{"v", x.v}, {"intent_uuid", x.intent_uuid}, {"strategy_name", x.strategy_name},
       {"kind", x.kind}, {"asset_base", x.asset_base}, {"qty_nano", x.quantity_nano},
       {"entry_price", x.suggested_entry_price_micro},
       {"risk_at_stop", x.risk_at_stop_micro}, {"emitted_at_ns", x.emitted_at_ns}};
  PROPR_PO("stop", stop_loss_price_micro); PROPR_PO("tp", take_profit_price_micro);
}
inline void from_json(const nlohmann::json& j, IntentV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("intent_uuid", intent_uuid);
  PROPR_G("strategy_name", strategy_name); PROPR_GD("kind", kind, IntentKindV1::OpenLong);
  PROPR_G("asset_base", asset_base); PROPR_G("qty_nano", quantity_nano);
  PROPR_G("entry_price", suggested_entry_price_micro);
  PROPR_G("risk_at_stop", risk_at_stop_micro); PROPR_G("emitted_at_ns", emitted_at_ns);
  PROPR_O("stop", stop_loss_price_micro); PROPR_O("tp", take_profit_price_micro);
}

inline void to_json(nlohmann::json& j, const OrderCommandV1& x) {
  j = {{"v", x.v}, {"command_uuid", x.command_uuid}, {"intent_uuid", x.intent_uuid},
       {"order_group_id", x.order_group_id}, {"entry_intent_id", x.entry_intent_id},
       {"asset_base", x.asset_base}, {"entry_side", x.entry_side},
       {"position_side", x.position_side}, {"qty_nano", x.quantity_nano},
       {"entry_limit_price", x.entry_limit_price_micro},
       {"expected_delta", x.expected_position_delta_micro},
       {"max_slippage_bps", x.max_slippage_bps}, {"issued_at_ns", x.issued_at_ns},
       {"expires_at_ns", x.expires_at_ns}, {"hmac_hex", x.hmac_hex}};
  PROPR_PO("stop_intent_id", stop_intent_id); PROPR_PO("tp_intent_id", tp_intent_id);
  PROPR_PO("stop_trigger", stop_trigger_price_micro); PROPR_PO("tp_price", tp_price_micro);
}
inline void from_json(const nlohmann::json& j, OrderCommandV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("command_uuid", command_uuid);
  PROPR_G("intent_uuid", intent_uuid); PROPR_G("order_group_id", order_group_id);
  PROPR_G("entry_intent_id", entry_intent_id); PROPR_G("asset_base", asset_base);
  PROPR_G("entry_side", entry_side); PROPR_G("position_side", position_side);
  PROPR_G("qty_nano", quantity_nano); PROPR_G("entry_limit_price", entry_limit_price_micro);
  PROPR_G("expected_delta", expected_position_delta_micro);
  PROPR_G("max_slippage_bps", max_slippage_bps); PROPR_G("issued_at_ns", issued_at_ns);
  PROPR_G("expires_at_ns", expires_at_ns); PROPR_G("hmac_hex", hmac_hex);
  PROPR_O("stop_intent_id", stop_intent_id); PROPR_O("tp_intent_id", tp_intent_id);
  PROPR_O("stop_trigger", stop_trigger_price_micro); PROPR_O("tp_price", tp_price_micro);
}

inline void to_json(nlohmann::json& j, const RiskDecisionV1& x) {
  j = {{"v", x.v}, {"intent_uuid", x.intent_uuid}, {"outcome", x.outcome},
       {"reason", x.reason}, {"detail", x.detail}, {"decided_at_ns", x.decided_at_ns}};
  PROPR_PO("command", command);
}
inline void from_json(const nlohmann::json& j, RiskDecisionV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("intent_uuid", intent_uuid);
  PROPR_GD("outcome", outcome, RiskOutcomeV1::Reject);
  PROPR_GD("reason", reason, RiskReasonV1::InvalidIntent);
  PROPR_G("detail", detail); PROPR_G("decided_at_ns", decided_at_ns);
  PROPR_O("command", command);
}

inline void to_json(nlohmann::json& j, const ExecutionReportV1& x) {
  j = {{"v", x.v}, {"command_uuid", x.command_uuid}, {"intent_uuid", x.intent_uuid},
       {"status", x.status}, {"detail", x.detail}, {"filled_qty_nano", x.filled_quantity_nano},
       {"avg_fill_price", x.average_fill_price_micro}, {"fee", x.fee_micro}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, ExecutionReportV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("command_uuid", command_uuid);
  PROPR_G("intent_uuid", intent_uuid); PROPR_GD("status", status, ExecutionStatusV1::NetworkError);
  PROPR_G("detail", detail); PROPR_G("filled_qty_nano", filled_quantity_nano);
  PROPR_G("avg_fill_price", average_fill_price_micro); PROPR_G("fee", fee_micro);
  PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const FillV1& x) {
  j = {{"v", x.v}, {"trade_id", x.trade_id}, {"order_id", x.order_id},
       {"position_id", x.position_id}, {"asset_base", x.asset_base}, {"side", x.side},
       {"qty_nano", x.quantity_nano}, {"price", x.price_micro},
       {"mark_at_order", x.mark_price_at_order_micro}, {"fee", x.fee_micro},
       {"slippage", x.slippage_micro}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, FillV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("trade_id", trade_id); PROPR_G("order_id", order_id);
  PROPR_G("position_id", position_id); PROPR_G("asset_base", asset_base); PROPR_G("side", side);
  PROPR_G("qty_nano", quantity_nano); PROPR_G("price", price_micro);
  PROPR_G("mark_at_order", mark_price_at_order_micro); PROPR_G("fee", fee_micro);
  PROPR_G("slippage", slippage_micro); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const PositionUpdateV1& x) {
  j = {{"v", x.v}, {"position_id", x.position_id}, {"asset_base", x.asset_base},
       {"position_side", x.position_side}, {"qty_nano", x.quantity_nano},
       {"entry_price", x.entry_price_micro}, {"mark_price", x.mark_price_micro},
       {"upnl", x.unrealized_pnl_micro}, {"rpnl", x.realized_pnl_micro},
       {"margin_used", x.margin_used_micro}, {"status", x.status}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, PositionUpdateV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("position_id", position_id);
  PROPR_G("asset_base", asset_base); PROPR_G("position_side", position_side);
  PROPR_G("qty_nano", quantity_nano); PROPR_G("entry_price", entry_price_micro);
  PROPR_G("mark_price", mark_price_micro); PROPR_G("upnl", unrealized_pnl_micro);
  PROPR_G("rpnl", realized_pnl_micro); PROPR_G("margin_used", margin_used_micro);
  PROPR_GD("status", status, PositionStatusV1::Updated); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const KillSwitchTripV1& x) {
  j = {{"v", x.v}, {"reason", x.reason}, {"detail", x.detail},
       {"equity", x.equity_at_trip_micro}, {"headroom", x.headroom_at_trip_micro},
       {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, KillSwitchTripV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_GD("reason", reason, KillSwitchReasonV1::ManualHalt);
  PROPR_G("detail", detail); PROPR_G("equity", equity_at_trip_micro);
  PROPR_G("headroom", headroom_at_trip_micro); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const ReconcileDivergenceV1& x) {
  j = {{"v", x.v}, {"field", x.field}, {"detail", x.detail}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, ReconcileDivergenceV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_GD("field", field, ReconcileFieldV1::Balance);
  PROPR_G("detail", detail); PROPR_G("at_ns", at_ns);
}

inline void to_json(nlohmann::json& j, const DailyResetV1& x) {
  j = {{"v", x.v}, {"equity_snapshot", x.equity_snapshot_micro}, {"boundary_ns", x.boundary_ns}};
}
inline void from_json(const nlohmann::json& j, DailyResetV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("equity_snapshot", equity_snapshot_micro);
  PROPR_G("boundary_ns", boundary_ns);
}

inline void to_json(nlohmann::json& j, const WsStatusV1& x) {
  j = {{"v", x.v}, {"ws_name", x.ws_name}, {"connected", x.connected}, {"at_ns", x.at_ns}};
}
inline void from_json(const nlohmann::json& j, WsStatusV1& x) {
  PROPR_GD("v", v, kVersion); PROPR_G("ws_name", ws_name);
  PROPR_G("connected", connected); PROPR_G("at_ns", at_ns);
}

#undef PROPR_G
#undef PROPR_GD
#undef PROPR_O
#undef PROPR_PO

}  // namespace propr::schemas::v1

namespace propr::core {
using KillSwitchTrip = schemas::v1::KillSwitchTripV1;
}  // namespace propr::core
