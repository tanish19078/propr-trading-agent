#include "quicktrade/risk/trailing_stop.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>

namespace quicktrade::risk {

StopTightenResult evaluate_stop_tightening(core::PositionSide side,
                                           core::Price entry_price_micro,
                                           core::Price initial_risk_px_micro,
                                           core::Price current_stop_micro,
                                           core::Price best_mark_micro,
                                           bool breakeven_armed,
                                           core::Price mark_micro,
                                           const StopTightenParams& params) noexcept {
  StopTightenResult res;
  res.best_mark_micro = best_mark_micro;
  res.stop_micro = current_stop_micro;
  res.breakeven_armed = breakeven_armed;

  if (mark_micro <= 0 || entry_price_micro <= 0 || initial_risk_px_micro <= 0) {
    return res;
  }
  if (params.breakeven_trigger_r_bps <= 0 && params.trail_distance_r_bps <= 0) {
    return res;
  }

  const bool is_long = (side == core::PositionSide::Long);
  if (is_long) {
    if (mark_micro > res.best_mark_micro) res.best_mark_micro = mark_micro;
  } else {
    if (res.best_mark_micro <= 0 || mark_micro < res.best_mark_micro) {
      res.best_mark_micro = mark_micro;
    }
  }

  const core::Price excursion =
      is_long ? (res.best_mark_micro - entry_price_micro)
              : (entry_price_micro - res.best_mark_micro);
  if (excursion <= 0) return res;

  core::Price desired = current_stop_micro;
  bool be_triggered_now = false;
  bool be_moved = false;
  bool trail_moved = false;

  if (params.breakeven_trigger_r_bps > 0 && !breakeven_armed) {
    const core::Price trigger = static_cast<core::Price>(
        (static_cast<__int128>(initial_risk_px_micro) * params.breakeven_trigger_r_bps) / 10000);
    if (excursion >= trigger) {
      res.breakeven_armed = true;
      const core::Price cost_buf = static_cast<core::Price>(
          (static_cast<__int128>(entry_price_micro) * std::max(0, params.round_trip_cost_bps)) /
          10000);
      core::Price be_stop =
          is_long ? (entry_price_micro + cost_buf) : (entry_price_micro - cost_buf);
      if (is_long && be_stop >= mark_micro) be_stop = entry_price_micro;
      if (!is_long && be_stop <= mark_micro) be_stop = entry_price_micro;
      const bool safe_be =
          is_long ? (be_stop > 0 && be_stop < mark_micro) : (be_stop > mark_micro);
      if (safe_be &&
          (desired <= 0 || (is_long ? be_stop > desired : be_stop < desired))) {
        desired = be_stop;
        be_triggered_now = true;
        be_moved = true;
      }
    }
  }

  const bool trail_ready =
      params.trail_distance_r_bps > 0 &&
      (params.breakeven_trigger_r_bps <= 0 || res.breakeven_armed);
  if (trail_ready) {
    const core::Price trail_dist = static_cast<core::Price>(
        (static_cast<__int128>(initial_risk_px_micro) * params.trail_distance_r_bps) / 10000);
    const core::Price cand =
        is_long ? (res.best_mark_micro - trail_dist) : (res.best_mark_micro + trail_dist);
    // Keep candidate strictly on the protective side of mark so it doesn't immediately market-fill.
    const bool safe_side =
        is_long ? (cand > 0 && cand < mark_micro) : (cand > mark_micro);
    if (safe_side && (desired <= 0 || (is_long ? cand > desired : cand < desired))) {
      desired = cand;
      trail_moved = true;
    }
  }

  if (desired <= 0 || desired == current_stop_micro) return res;
  const bool strictly_tighter =
      (current_stop_micro <= 0) ||
      (is_long ? desired > current_stop_micro : desired < current_stop_micro);
  if (!strictly_tighter) return res;

  // Enforce minimum amendment step for trailing updates (breakeven promotion always fires immediately).
  if (!be_triggered_now && current_stop_micro > 0 && params.min_amend_bps > 0) {
    const core::Price step =
        is_long ? (desired - current_stop_micro) : (current_stop_micro - desired);
    const core::Price min_step = static_cast<core::Price>(
        (static_cast<__int128>(mark_micro) * params.min_amend_bps) / 10000);
    if (step < min_step) return res;
  }

  res.stop_micro = desired;
  res.breakeven_moved = be_moved;
  res.trail_moved = trail_moved;
  res.changed = true;
  return res;
}

void TrailingStopTracker::register_position(const std::string& asset_base,
                                            core::PositionSide side,
                                            core::Qty quantity_nano,
                                            core::Price entry_price_micro,
                                            core::Price stop_price_micro,
                                            std::uint64_t sl_oid,
                                            std::string sl_cloid) {
  if (asset_base.empty() || quantity_nano <= 0 || entry_price_micro <= 0) return;
  TrackState st;
  st.asset_base = asset_base;
  st.side = side;
  st.quantity_nano = quantity_nano;
  st.entry_price_micro = entry_price_micro;
  st.current_stop_micro = stop_price_micro;
  st.best_mark_micro = entry_price_micro;
  st.sl_oid = sl_oid;
  st.sl_cloid = std::move(sl_cloid);
  if (stop_price_micro > 0) {
    const core::Price gap = (side == core::PositionSide::Long)
                                ? (entry_price_micro - stop_price_micro)
                                : (stop_price_micro - entry_price_micro);
    if (gap > 0) st.initial_risk_px_micro = gap;
  }
  states_[asset_base] = std::move(st);
}

void TrailingStopTracker::reconcile_position(const std::string& asset_base,
                                             core::PositionSide side,
                                             core::Qty quantity_nano,
                                             core::Price entry_price_micro,
                                             std::optional<core::Price> venue_stop_micro,
                                             std::optional<std::uint64_t> venue_sl_oid,
                                             std::string_view venue_sl_cloid) {
  if (asset_base.empty() || quantity_nano <= 0 || entry_price_micro <= 0) return;
  auto it = states_.find(asset_base);
  if (it == states_.end() || it->second.side != side) {
    register_position(asset_base, side, quantity_nano, entry_price_micro,
                      venue_stop_micro.value_or(0), venue_sl_oid.value_or(0),
                      std::string(venue_sl_cloid));
    return;
  }
  auto& st = it->second;
  st.quantity_nano = quantity_nano;
  st.entry_price_micro = entry_price_micro;
  if (st.best_mark_micro <= 0) st.best_mark_micro = entry_price_micro;
  if (venue_sl_oid.has_value() && *venue_sl_oid > 0) st.sl_oid = *venue_sl_oid;
  if (!venue_sl_cloid.empty()) st.sl_cloid = std::string(venue_sl_cloid);
  if (venue_stop_micro.has_value() && *venue_stop_micro > 0) {
    if (st.current_stop_micro <= 0) {
      st.current_stop_micro = *venue_stop_micro;
    } else {
      // Keep the tighter stop monotonically.
      const bool tighter = (side == core::PositionSide::Long)
                               ? (*venue_stop_micro > st.current_stop_micro)
                               : (*venue_stop_micro < st.current_stop_micro);
      if (tighter) st.current_stop_micro = *venue_stop_micro;
    }
    if (st.initial_risk_px_micro <= 0) {
      const core::Price gap = (side == core::PositionSide::Long)
                                  ? (entry_price_micro - *venue_stop_micro)
                                  : (*venue_stop_micro - entry_price_micro);
      if (gap > 0) st.initial_risk_px_micro = gap;
    }
  }
}

void TrailingStopTracker::set_sl_oid(std::string_view asset_base,
                                     std::uint64_t oid,
                                     std::string_view cloid) {
  auto it = states_.find(std::string(asset_base));
  if (it == states_.end()) return;
  if (oid > 0) it->second.sl_oid = oid;
  if (!cloid.empty()) it->second.sl_cloid = std::string(cloid);
}

void TrailingStopTracker::confirm_stop_amended(std::string_view asset_base,
                                               core::Price new_stop_micro,
                                               std::uint64_t new_sl_oid) {
  auto it = states_.find(std::string(asset_base));
  if (it == states_.end() || new_stop_micro <= 0) return;
  auto& st = it->second;
  const bool is_long = (st.side == core::PositionSide::Long);
  if (st.current_stop_micro <= 0 ||
      (is_long ? new_stop_micro > st.current_stop_micro
               : new_stop_micro < st.current_stop_micro)) {
    st.current_stop_micro = new_stop_micro;
  }
  if (is_long ? (st.current_stop_micro >= st.entry_price_micro)
              : (st.current_stop_micro <= st.entry_price_micro)) {
    st.breakeven_armed = true;
  }
  if (new_sl_oid > 0) st.sl_oid = new_sl_oid;
}

void TrailingStopTracker::erase(std::string_view asset_base) {
  states_.erase(std::string(asset_base));
}

void TrailingStopTracker::prune_except(const std::vector<std::string>& open_assets) {
  std::set<std::string> keep(open_assets.begin(), open_assets.end());
  for (auto it = states_.begin(); it != states_.end();) {
    if (keep.find(it->first) == keep.end()) {
      it = states_.erase(it);
    } else {
      ++it;
    }
  }
}

std::optional<core::Price> TrailingStopTracker::evaluate_mark(std::string_view asset_base,
                                                              core::Price mark_micro) {
  if (mark_micro <= 0) return std::nullopt;
  if (cfg_.breakeven_trigger_r_bps <= 0 && cfg_.trail_distance_r_bps <= 0) {
    return std::nullopt;
  }
  auto it = states_.find(std::string(asset_base));
  if (it == states_.end()) return std::nullopt;
  auto& st = it->second;
  if (st.quantity_nano <= 0 || st.entry_price_micro <= 0 || st.initial_risk_px_micro <= 0) {
    return std::nullopt;
  }

  const StopTightenParams params{
      .breakeven_trigger_r_bps = cfg_.breakeven_trigger_r_bps,
      .trail_distance_r_bps = cfg_.trail_distance_r_bps,
      .round_trip_cost_bps = cfg_.round_trip_cost_bps,
      .min_amend_bps = cfg_.min_amend_bps,
  };
  const auto res = evaluate_stop_tightening(
      st.side, st.entry_price_micro, st.initial_risk_px_micro, st.current_stop_micro,
      st.best_mark_micro, st.breakeven_armed, mark_micro, params);
  st.best_mark_micro = res.best_mark_micro;
  if (!res.changed) return std::nullopt;
  return res.stop_micro;
}

std::optional<TrailingStopTracker::TrackState> TrailingStopTracker::get(
    std::string_view asset_base) const {
  const auto it = states_.find(std::string(asset_base));
  if (it == states_.end()) return std::nullopt;
  return it->second;
}

std::vector<std::uint8_t> TrailingStopTracker::serialize_json() const {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& [_, st] : states_) {
    arr.push_back({
        {"asset_base", st.asset_base},
        {"side", st.side == core::PositionSide::Long ? "long" : "short"},
        {"qty_nano", st.quantity_nano},
        {"entry_px", st.entry_price_micro},
        {"init_risk_px", st.initial_risk_px_micro},
        {"stop_px", st.current_stop_micro},
        {"best_mark", st.best_mark_micro},
        {"be_armed", st.breakeven_armed},
        {"sl_oid", st.sl_oid},
        {"sl_cloid", st.sl_cloid},
    });
  }
  const std::string s = arr.dump();
  return std::vector<std::uint8_t>(s.begin(), s.end());
}

bool TrailingStopTracker::deserialize_json(const std::vector<std::uint8_t>& blob) {
  if (blob.empty()) return false;
  try {
    const auto arr = nlohmann::json::parse(blob.begin(), blob.end());
    if (!arr.is_array()) return false;
    std::map<std::string, TrackState> loaded;
    for (const auto& item : arr) {
      if (!item.is_object()) continue;
      TrackState st;
      st.asset_base = item.value("asset_base", std::string{});
      if (st.asset_base.empty()) continue;
      st.side = (item.value("side", std::string("long")) == "short")
                    ? core::PositionSide::Short
                    : core::PositionSide::Long;
      st.quantity_nano = item.value("qty_nano", core::Qty{0});
      st.entry_price_micro = item.value("entry_px", core::Price{0});
      st.initial_risk_px_micro = item.value("init_risk_px", core::Price{0});
      st.current_stop_micro = item.value("stop_px", core::Price{0});
      st.best_mark_micro = item.value("best_mark", core::Price{0});
      st.breakeven_armed = item.value("be_armed", false);
      st.sl_oid = item.value("sl_oid", std::uint64_t{0});
      st.sl_cloid = item.value("sl_cloid", std::string{});
      loaded[st.asset_base] = std::move(st);
    }
    states_ = std::move(loaded);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

}  // namespace quicktrade::risk
