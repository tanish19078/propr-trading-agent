#include "quicktrade/exec/order_manager.h"

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "quicktrade/schemas/sign.h"

namespace quicktrade::exec {

namespace {
using schemas::v1::ExecutionReportV1;
using schemas::v1::ExecutionStatusV1;
using schemas::v1::OrderCommandV1;

const char* status_str(ExecutionStatusV1 s) noexcept {
  switch (s) {
    case ExecutionStatusV1::Accepted: return "accepted";
    case ExecutionStatusV1::RejectedExpired: return "rejected_expired";
    case ExecutionStatusV1::RejectedBadHmac: return "rejected_bad_hmac";
    case ExecutionStatusV1::RejectedNotLive: return "rejected_not_live";
    case ExecutionStatusV1::Filled: return "filled";
    case ExecutionStatusV1::PartiallyFilled: return "partially_filled";
    case ExecutionStatusV1::Cancelled: return "cancelled";
    case ExecutionStatusV1::NetworkError: return "network_error";
  }
  return "network_error";
}

std::string format_report_json(const ExecutionReportV1& r) {
  return fmt::format(
      R"({{"v":{},"command_uuid":"{}","intent_uuid":"{}","status":"{}","filled_qty_nano":{},"avg_fill_price":{},"fee":{},"at_ns":{}}})",
      r.v, r.command_uuid, r.intent_uuid, status_str(r.status),
      r.filled_quantity_nano, r.average_fill_price_micro, r.fee_micro, r.at_ns);
}

std::string format_cmd_json(const OrderCommandV1& c, const char* status) {
  return fmt::format(
      R"({{"v":{},"command_uuid":"{}","intent_uuid":"{}","order_group_id":"{}","entry_intent_id":"{}","asset_base":"{}","entry_side":"{}","position_side":"{}","qty_nano":{},"entry_limit_price":{},"issued_at_ns":{},"expires_at_ns":{},"_status":"{}"}})",
      c.v, c.command_uuid, c.intent_uuid, c.order_group_id, c.entry_intent_id,
      c.asset_base, c.entry_side, c.position_side, c.quantity_nano,
      c.entry_limit_price_micro, c.issued_at_ns, c.expires_at_ns, status);
}
}  // namespace

OrderManager::OrderManager(OrderExecutor& executor,
                           persist::Journal& journal,
                           const app::StateMachine& sm,
                           const core::Clock& clock,
                           std::string hmac_secret)
    : executor_(executor),
      journal_(journal),
      sm_(sm),
      clock_(clock),
      hmac_secret_(std::move(hmac_secret)) {}

void OrderManager::journal_command_(const OrderCommandV1& cmd, const char* status) {
  persist::Journal::IntentRecord rec;
  rec.intent_uuid = cmd.command_uuid;
  rec.order_group_id = cmd.order_group_id;
  if (cmd.stop_intent_id && cmd.tp_intent_id) {
    rec.intent_ids_json = fmt::format(R"({{"entry":"{}","stop":"{}","tp":"{}"}})",
                                      cmd.entry_intent_id, *cmd.stop_intent_id,
                                      *cmd.tp_intent_id);
  } else if (cmd.stop_intent_id) {
    rec.intent_ids_json = fmt::format(R"({{"entry":"{}","stop":"{}"}})",
                                      cmd.entry_intent_id, *cmd.stop_intent_id);
  } else {
    rec.intent_ids_json = fmt::format(R"({{"entry":"{}"}})", cmd.entry_intent_id);
  }
  rec.status = status;
  rec.created_at_ns = cmd.issued_at_ns;
  journal_.write_issued_command(clock_.now_ns(), format_cmd_json(cmd, status), rec);
}

void OrderManager::journal_report_(const ExecutionReportV1& rep) {
  journal_.write_event(rep.at_ns, "execution_report", format_report_json(rep));
}

ExecutionReportV1 OrderManager::execute(const OrderCommandV1& cmd) {
  const core::Nanos now = clock_.now_ns();
  ExecutionReportV1 r;
  r.command_uuid = cmd.command_uuid;
  r.intent_uuid = cmd.intent_uuid;
  r.at_ns = now;

  if (!schemas::verify(cmd, hmac_secret_)) {
    r.status = ExecutionStatusV1::RejectedBadHmac;
    r.detail = "hmac mismatch";
    journal_report_(r);
    return r;
  }

  if (now > cmd.expires_at_ns) {
    r.status = ExecutionStatusV1::RejectedExpired;
    r.detail = "command expired";
    journal_report_(r);
    return r;
  }

  if (!sm_.allows_new_entries()) {
    r.status = ExecutionStatusV1::RejectedNotLive;
    r.detail = std::string("state=") + app::to_string(sm_.state());
    journal_report_(r);
    return r;
  }

  journal_command_(cmd, "issued");
  ExecutionReportV1 backend = executor_.place(cmd);
  backend.command_uuid = cmd.command_uuid;
  backend.intent_uuid = cmd.intent_uuid;
  if (backend.at_ns == 0) backend.at_ns = clock_.now_ns();

  const bool ok = (backend.status == ExecutionStatusV1::Accepted ||
                   backend.status == ExecutionStatusV1::Filled ||
                   backend.status == ExecutionStatusV1::PartiallyFilled);
  journal_.write_execution_outcome(backend.at_ns, format_report_json(backend),
                                   cmd.command_uuid, ok);
  return backend;
}

ExecutionReportV1 OrderManager::flatten_all(const account::Account& account) {
  ExecutionReportV1 cancel = executor_.cancel_all();
  journal_report_(cancel);

  for (const auto& p : account.open_positions()) {
    auto rep = executor_.close(
        p.asset.base,
        p.side == core::PositionSide::Long ? "long" : "short",
        p.quantity);
    journal_report_(rep);
  }
  cancel.detail = "flatten_complete";
  return cancel;
}

OrderManager::ReconcileSummary OrderManager::reconcile_unresolved(
    const std::unordered_set<std::string>& live_ids) {
  ReconcileSummary sum;
  const core::Nanos now = clock_.now_ns();
  for (const auto& r : journal_.unresolved_intents()) {
    bool matched = live_ids.contains(r.intent_uuid) || live_ids.contains(r.order_group_id);
    if (!matched && !live_ids.empty() && !r.intent_ids_json.empty()) {
      try {
        const auto j = nlohmann::json::parse(r.intent_ids_json);
        if (j.is_object()) {
          for (auto it = j.begin(); it != j.end(); ++it) {
            if (it->is_string() && live_ids.contains(it->get<std::string>())) {
              matched = true;
              break;
            }
          }
        }
      } catch (const std::exception&) {
      }
    }
    if (matched) {
      journal_.update_intent_status(r.intent_uuid, "reconciled_live", now);
      ++sum.reconciled_live;
    } else {
      journal_.update_intent_status(r.intent_uuid, "abandoned_on_boot", now);
      ++sum.abandoned;
    }
  }
  return sum;
}

void OrderManager::retry_unresolved() {
  (void)reconcile_unresolved({});
}

}  // namespace quicktrade::exec
