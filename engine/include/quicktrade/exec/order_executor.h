#pragma once

#include "quicktrade/schemas/v1.h"

namespace quicktrade::exec {

// Venue-agnostic execution boundary. Implementations:
//   - sim::ExchangeSimulator: deterministic in-process perp simulator.
//   - venue::HyperliquidExecutor: optional Hyperliquid Perps L1 adapter (quicktrade_hyperliquid).
//
// OrderManager holds an OrderExecutor& and never depends on a concrete venue.
class OrderExecutor {
 public:
  virtual ~OrderExecutor() = default;

  // Submit a verified OrderCommand. Implementations MAY block on network IO.
  virtual schemas::v1::ExecutionReportV1 place(const schemas::v1::OrderCommandV1& cmd) = 0;

  // Cancel everything resting. Uses the reserved-rate path.
  virtual schemas::v1::ExecutionReportV1 cancel_all() = 0;

  // Close a specific asset position. Uses the reserved-rate path.
  virtual schemas::v1::ExecutionReportV1 close(const std::string& asset_base,
                                                const std::string& position_side,
                                                core::Qty quantity_nano) = 0;
};

}  // namespace quicktrade::exec
