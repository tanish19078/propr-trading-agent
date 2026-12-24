#pragma once

#include <string>

#include "quicktrade/account/account.h"
#include "quicktrade/app/state_machine.h"
#include "quicktrade/core/clock.h"
#include "quicktrade/exec/order_executor.h"
#include "quicktrade/persist/journal.h"
#include "quicktrade/schemas/v1.h"

namespace quicktrade::exec {

// Verifies, journals, and submits OrderCommandV1 values. The RiskEngine has already
// decided; this layer enforces ONLY:
//   (a) the HMAC on the command matches our session secret,
//   (b) the command has not expired,
//   (c) the state machine still allows trading.
//
// All three rejections are journaled. Transport errors do not consume the command -
// the journal entry stays "issued" so the next startup can retry idempotently with
// the same order_group_id / intent_id values.
class OrderManager {
 public:
  OrderManager(OrderExecutor& executor,
               persist::Journal& journal,
               const app::StateMachine& sm,
               const core::Clock& clock,
               std::string hmac_secret);

  schemas::v1::ExecutionReportV1 execute(const schemas::v1::OrderCommandV1& cmd);

  // Flatten everything we know about. Each executor call is journaled.
  // Used by the kill-switch path; safe to call from any state >= LIVE.
  schemas::v1::ExecutionReportV1 flatten_all(const account::Account& account);

  // After process restart: walk the journal and mark any "issued"-but-unresolved
  // commands as "recovered". The next reconcile pass will reflect the real state.
  void retry_unresolved();

 private:
  void journal_command_(const schemas::v1::OrderCommandV1& cmd, const char* status);
  void journal_report_(const schemas::v1::ExecutionReportV1& rep);

  OrderExecutor& executor_;
  persist::Journal& journal_;
  const app::StateMachine& sm_;
  const core::Clock& clock_;
  std::string hmac_secret_;
};

}  // namespace quicktrade::exec
