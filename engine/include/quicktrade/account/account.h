#pragma once

#include <cstddef>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "quicktrade/account/position.h"
#include "quicktrade/core/types.h"

namespace quicktrade::account {

// In-memory mirror of account state and open positions.
// Single source of truth on the risk path.
class Account {
 public:
  struct Snapshot {
    core::Money balance{0};
    core::Money unrealized_pnl{0};
    core::Money isolated_margin{0};
    core::Money cross_margin{0};
    core::Money high_water_mark{0};
    core::Money equity{0};
    core::Money free_margin{0};
    core::Money total_exposure_notional{0};
    core::Money total_open_risk_micro{0};
    std::size_t open_positions{0};
  };

  struct FastMetrics {
    core::Money equity{0};
    core::Money high_water_mark{0};
    std::size_t open_positions{0};
  };

  explicit Account(bool thread_safe = true) noexcept : thread_safe_(thread_safe) {}

  void set_id(core::AccountId id) { id_ = std::move(id); }
  const core::AccountId& id() const { return id_; }

  void apply_account_update(core::Money balance,
                            core::Money total_unrealized_pnl,
                            core::Money isolated_position_margin,
                            core::Money cross_position_margin,
                            core::Money high_water_mark);

  // Single-lock, zero-allocation fast path updating an open position's mark/uPnL
  // together with account balance, uPnL, margin, and HWM.
  void update_position_mark_and_account(std::string_view pos_id,
                                        core::Price mark_price,
                                        core::Money pos_unrealized_pnl,
                                        core::Money balance,
                                        core::Money total_unrealized_pnl,
                                        core::Money isolated_position_margin,
                                        core::Money cross_position_margin,
                                        core::Money high_water_mark,
                                        core::Price stop_price = -1);

  void upsert_position(Position p);
  void set_position_stop(std::string_view asset_base, core::Price stop_price);
  void raise_high_water_mark(core::Money hwm);
  void erase_position(const core::PositionId& id);
  void clear_positions();

  // Consistent snapshot of all risk-relevant metrics.
  Snapshot snapshot() const;

  // Lightweight O(1) read of equity, HWM, and open-position count (no map scan).
  FastMetrics fast_metrics() const noexcept;

  // equity = balance + total_unrealized_pnl + isolated_position_margin
  core::Money equity() const;
  core::Money balance() const;
  core::Money total_unrealized_pnl() const;
  core::Money isolated_position_margin() const;
  core::Money cross_position_margin() const;
  core::Money high_water_mark() const;

  std::vector<Position> open_positions() const;
  std::optional<Position> position_for(const core::Asset& asset) const;
  bool has_open_position(std::string_view asset_base) const;
  bool has_margin_for(core::Money required_margin) const;

 private:
  struct Guard {
    std::mutex* m;
    explicit Guard(std::mutex& mu, bool enabled) noexcept : m(enabled ? &mu : nullptr) {
      if (m) m->lock();
    }
    ~Guard() noexcept {
      if (m) m->unlock();
    }
    Guard(const Guard&) = delete;
    Guard& operator=(const Guard&) = delete;
  };

  bool thread_safe_{true};
  mutable std::mutex mu_;
  core::AccountId id_;
  core::Money balance_{0};
  core::Money total_unrealized_pnl_{0};
  core::Money isolated_position_margin_{0};
  core::Money cross_position_margin_{0};
  core::Money high_water_mark_{0};
  std::unordered_map<std::string, Position> positions_by_id_;
};

}  // namespace quicktrade::account
