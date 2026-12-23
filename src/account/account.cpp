#include "propr/account/account.h"

namespace propr::account {

void Account::apply_account_update(core::Money balance,
                                   core::Money total_unrealized_pnl,
                                   core::Money isolated_position_margin,
                                   core::Money cross_position_margin,
                                   core::Money high_water_mark) {
  std::lock_guard<std::mutex> g(mu_);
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
                                               core::Money high_water_mark) {
  std::lock_guard<std::mutex> g(mu_);
  if (positions_by_id_.size() == 1) {
    auto it = positions_by_id_.begin();
    if (it->first == pos_id) {
      it->second.mark_price = mark_price;
      it->second.unrealized_pnl = pos_unrealized_pnl;
    }
  } else {
    for (auto& [k, p] : positions_by_id_) {
      if (k == pos_id) {
        p.mark_price = mark_price;
        p.unrealized_pnl = pos_unrealized_pnl;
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
  std::lock_guard<std::mutex> g(mu_);
  if (p.is_flat()) {
    positions_by_id_.erase(p.id.value);
  } else {
    positions_by_id_[p.id.value] = std::move(p);
  }
}

void Account::erase_position(const core::PositionId& id) {
  std::lock_guard<std::mutex> g(mu_);
  positions_by_id_.erase(id.value);
}

void Account::clear_positions() {
  std::lock_guard<std::mutex> g(mu_);
  positions_by_id_.clear();
}

Account::Snapshot Account::snapshot() const {
  std::lock_guard<std::mutex> g(mu_);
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
    }
  }
  return s;
}

core::Money Account::equity() const {
  std::lock_guard<std::mutex> g(mu_);
  return balance_ + total_unrealized_pnl_ + isolated_position_margin_;
}

core::Money Account::balance() const {
  std::lock_guard<std::mutex> g(mu_);
  return balance_;
}
core::Money Account::total_unrealized_pnl() const {
  std::lock_guard<std::mutex> g(mu_);
  return total_unrealized_pnl_;
}
core::Money Account::isolated_position_margin() const {
  std::lock_guard<std::mutex> g(mu_);
  return isolated_position_margin_;
}
core::Money Account::cross_position_margin() const {
  std::lock_guard<std::mutex> g(mu_);
  return cross_position_margin_;
}
core::Money Account::high_water_mark() const {
  std::lock_guard<std::mutex> g(mu_);
  return high_water_mark_;
}

std::vector<Position> Account::open_positions() const {
  std::lock_guard<std::mutex> g(mu_);
  std::vector<Position> out;
  out.reserve(positions_by_id_.size());
  for (const auto& [_, p] : positions_by_id_) {
    if (!p.is_flat()) out.push_back(p);
  }
  return out;
}

std::optional<Position> Account::position_for(const core::Asset& asset) const {
  std::lock_guard<std::mutex> g(mu_);
  for (const auto& [_, p] : positions_by_id_) {
    if (p.asset == asset && !p.is_flat()) return p;
  }
  return std::nullopt;
}

bool Account::has_open_position(std::string_view asset_base) const {
  std::lock_guard<std::mutex> g(mu_);
  for (const auto& [_, p] : positions_by_id_) {
    if (!p.is_flat() && p.asset.base == asset_base) return true;
  }
  return false;
}

bool Account::has_margin_for(core::Money required_margin) const {
  std::lock_guard<std::mutex> g(mu_);
  const core::Money free = balance_ - cross_position_margin_ - isolated_position_margin_;
  return free >= required_margin;
}

}  // namespace propr::account
