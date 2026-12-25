#include "quicktrade/account/account.h"

namespace quicktrade::account {

void Account::apply_account_update(core::Money balance,
                                   core::Money total_unrealized_pnl,
                                   core::Money isolated_position_margin,
                                   core::Money cross_position_margin,
                                   core::Money high_water_mark) {
  Guard g(mu_, thread_safe_);
  balance_ = balance;
  total_unrealized_pnl_ = total_unrealized_pnl;
  isolated_position_margin_ = isolated_position_margin;
  cross_position_margin_ = cross_position_margin;
  if (high_water_mark > high_water_mark_) high_water_mark_ = high_water_mark;
}

void Account::update_position_mark_and_account(std::string_view pos_id,
                                               core::Price mark_price,
                                               core::Money pos_unrealized_pnl,
                                               core::Money balance,
                                               core::Money total_unrealized_pnl,
                                               core::Money isolated_position_margin,
                                               core::Money cross_position_margin,
                                               core::Money high_water_mark,
                                               core::Price stop_price) {
  Guard g(mu_, thread_safe_);
  if (positions_by_id_.size() == 1) {
    auto it = positions_by_id_.begin();
    if (it->first == pos_id) {
      it->second.mark_price = mark_price;
      it->second.unrealized_pnl = pos_unrealized_pnl;
      if (stop_price >= 0) it->second.stop_price = stop_price;
    }
  } else {
    for (auto& [k, p] : positions_by_id_) {
      if (k == pos_id) {
        p.mark_price = mark_price;
        p.unrealized_pnl = pos_unrealized_pnl;
        if (stop_price >= 0) p.stop_price = stop_price;
        break;
      }
    }
  }
  balance_ = balance;
  total_unrealized_pnl_ = total_unrealized_pnl;
  isolated_position_margin_ = isolated_position_margin;
  cross_position_margin_ = cross_position_margin;
  if (high_water_mark > high_water_mark_) high_water_mark_ = high_water_mark;
}

void Account::upsert_position(Position p) {
  Guard g(mu_, thread_safe_);
  if (p.is_flat()) {
    positions_by_id_.erase(p.id.value);
  } else {
    positions_by_id_[p.id.value] = std::move(p);
  }
}

void Account::set_position_stop(std::string_view asset_base, core::Price stop_price) {
  Guard g(mu_, thread_safe_);
  for (auto& [_, p] : positions_by_id_) {
    if (!p.is_flat() && p.asset.base == asset_base) {
      p.stop_price = stop_price;
    }
  }
}

void Account::raise_high_water_mark(core::Money hwm) {
  Guard g(mu_, thread_safe_);
  if (hwm > high_water_mark_) high_water_mark_ = hwm;
}

void Account::erase_position(const core::PositionId& id) {
  Guard g(mu_, thread_safe_);
  positions_by_id_.erase(id.value);
}

void Account::clear_positions() {
  Guard g(mu_, thread_safe_);
  positions_by_id_.clear();
}

Account::Snapshot Account::snapshot() const {
  Guard g(mu_, thread_safe_);
  Snapshot s;
  s.balance = balance_;
  s.unrealized_pnl = total_unrealized_pnl_;
  s.isolated_margin = isolated_position_margin_;
  s.cross_margin = cross_position_margin_;
  s.high_water_mark = high_water_mark_;
  s.equity = balance_ + total_unrealized_pnl_ + isolated_position_margin_;
  s.free_margin = balance_ - cross_position_margin_ - isolated_position_margin_;
  for (const auto& [_, p] : positions_by_id_) {
    if (!p.is_flat()) {
      ++s.open_positions;
      const core::Price px = p.mark_price > 0 ? p.mark_price : p.entry_price;
      s.total_exposure_notional += core::notional(px, p.quantity);
      s.total_open_risk_micro += p.open_heat_micro();
    }
  }
  return s;
}

Account::FastMetrics Account::fast_metrics() const noexcept {
  Guard g(mu_, thread_safe_);
  return FastMetrics{
      .equity = balance_ + total_unrealized_pnl_ + isolated_position_margin_,
      .high_water_mark = high_water_mark_,
      .open_positions = positions_by_id_.size(),
  };
}

core::Money Account::equity() const {
  Guard g(mu_, thread_safe_);
  return balance_ + total_unrealized_pnl_ + isolated_position_margin_;
}

core::Money Account::balance() const {
  Guard g(mu_, thread_safe_);
  return balance_;
}
core::Money Account::total_unrealized_pnl() const {
  Guard g(mu_, thread_safe_);
  return total_unrealized_pnl_;
}
core::Money Account::isolated_position_margin() const {
  Guard g(mu_, thread_safe_);
  return isolated_position_margin_;
}
core::Money Account::cross_position_margin() const {
  Guard g(mu_, thread_safe_);
  return cross_position_margin_;
}
core::Money Account::high_water_mark() const {
  Guard g(mu_, thread_safe_);
  return high_water_mark_;
}

std::vector<Position> Account::open_positions() const {
  Guard g(mu_, thread_safe_);
  std::vector<Position> out;
  out.reserve(positions_by_id_.size());
  for (const auto& [_, p] : positions_by_id_) {
    if (!p.is_flat()) out.push_back(p);
  }
  return out;
}

std::optional<Position> Account::position_for(const core::Asset& asset) const {
  Guard g(mu_, thread_safe_);
  for (const auto& [_, p] : positions_by_id_) {
    if (p.asset == asset && !p.is_flat()) return p;
  }
  return std::nullopt;
}

bool Account::has_open_position(std::string_view asset_base) const {
  Guard g(mu_, thread_safe_);
  for (const auto& [_, p] : positions_by_id_) {
    if (!p.is_flat() && p.asset.base == asset_base) return true;
  }
  return false;
}

bool Account::has_margin_for(core::Money required_margin) const {
  Guard g(mu_, thread_safe_);
  const core::Money free = balance_ - cross_position_margin_ - isolated_position_margin_;
  return free >= required_margin;
}

}  // namespace quicktrade::account
