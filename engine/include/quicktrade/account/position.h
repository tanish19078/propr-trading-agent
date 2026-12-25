#pragma once

#include "quicktrade/core/types.h"

namespace quicktrade::account {

struct Position {
  core::PositionId id;
  core::Asset asset;
  core::PositionSide side{core::PositionSide::Long};
  core::Qty quantity{0};
  core::Price entry_price{0};
  core::Price mark_price{0};
  core::Money unrealized_pnl{0};
  core::Money realized_pnl{0};
  core::Money margin_used{0};
  core::Price stop_price{0};

  bool is_flat() const { return quantity == 0; }

  // Open heat (micro-USDC): worst-case loss from current mark (or entry) to protective stop.
  // Returns 0 when flat, when no stop is attached, or once stop is locked in profit past mark.
  core::Money open_heat_micro() const noexcept {
    if (is_flat() || stop_price <= 0) return 0;
    const core::Price ref = mark_price > 0 ? mark_price : entry_price;
    if (ref <= 0) return 0;
    const core::Price gap =
        (side == core::PositionSide::Long)
            ? (ref > stop_price ? (ref - stop_price) : 0)
            : (stop_price > ref ? (stop_price - ref) : 0);
    return gap > 0 ? core::notional(gap, quantity) : 0;
  }
};

}  // namespace quicktrade::account
