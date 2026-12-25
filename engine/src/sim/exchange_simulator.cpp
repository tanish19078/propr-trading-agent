#include "quicktrade/sim/exchange_simulator.h"

#include <algorithm>

namespace quicktrade::sim {

namespace {
using schemas::v1::AccountSnapshotV1;
using schemas::v1::ExecutionReportV1;
using schemas::v1::ExecutionStatusV1;
using schemas::v1::FillV1;
using schemas::v1::OrderCommandV1;
using schemas::v1::PositionStatusV1;
using schemas::v1::PositionUpdateV1;
using schemas::v1::TickV1;

core::Price apply_slip(core::Price mark, bool is_buy, int bps) noexcept {
  const __int128 factor = is_buy ? (10000 + bps) : (10000 - bps);
  return static_cast<core::Price>((static_cast<__int128>(mark) * factor) / 10000);
}

core::Money fee_for(core::Money notional_micro, int fee_bps) noexcept {
  return static_cast<core::Money>(
      (static_cast<__int128>(notional_micro) * fee_bps) / 10000);
}

core::Money calc_pnl(core::PositionSide side, core::Price entry,
                     core::Price exit_px, core::Qty qty) noexcept {
  const core::Money delta = core::notional(exit_px, qty) - core::notional(entry, qty);
  return side == core::PositionSide::Long ? delta : -delta;
}
}  // namespace

ExchangeSimulator::ExchangeSimulator(SimConfig cfg, account::Account& mirror,
                                     core::EventBus& bus, core::Clock& clock)
    : cfg_(std::move(cfg)),
      mirror_(mirror),
      bus_(bus),
      clock_(clock),
      rng_state_(cfg_.seed ^ 0x9E3779B97F4A7C15ULL),
      balance_(cfg_.starting_balance),
      hwm_(cfg_.starting_balance) {
  mirror_.set_id(core::AccountId{cfg_.account_id});
  mirror_.clear_positions();
  mirror_.apply_account_update(balance_, 0, 0, 0, hwm_);
  publish_account_snapshot_("boot");
}

double ExchangeSimulator::rng01_() noexcept {
  rng_state_ += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = rng_state_;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  z ^= (z >> 31);
  return static_cast<double>(z >> 11) * (1.0 / 9007199254740992.0);
}

core::Money ExchangeSimulator::balance() const {
  Guard g(mu_, cfg_.thread_safe);
  return balance_;
}

core::Money ExchangeSimulator::equity() const { return mirror_.equity(); }

core::Money ExchangeSimulator::max_drawdown() const {
  Guard g(mu_, cfg_.thread_safe);
  return max_drawdown_;
}

std::size_t ExchangeSimulator::get_or_create_slot_idx_(const std::string& base) {
  for (std::size_t i = 0; i < asset_slots_.size(); ++i) {
    if (asset_slots_[i].base == base) return i;
  }
  auto [mit, _] = last_mark_.try_emplace(base, 0);
  Holding* hp = nullptr;
  if (const auto hit = holdings_.find(base); hit != holdings_.end()) {
    hp = &hit->second;
  }
  asset_slots_.push_back(AssetSlot{base, &mit->second, hp});
  return asset_slots_.size() - 1;
}

void ExchangeSimulator::recompute_and_sync_mirror_() {
  core::Money total_upnl = 0;
  for (auto& [asset, h] : holdings_) {
    if (h.qty <= 0) {
      h.cached_upnl = 0;
      continue;
    }
    auto it = last_mark_.find(asset);
    const core::Price mark = (it != last_mark_.end()) ? it->second : h.avg_entry;
    const core::Money u = calc_pnl(h.side, h.avg_entry, mark, h.qty);
    h.cached_upnl = u;
    total_upnl += u;

    account::Position p;
    p.id = core::PositionId{"sim_pos_" + asset};
    p.asset = {asset};
    p.side = h.side;
    p.quantity = h.qty;
    p.entry_price = h.avg_entry;
    p.mark_price = mark;
    p.unrealized_pnl = u;
    p.stop_price = h.stop.value_or(0);
    mirror_.upsert_position(std::move(p));
  }
  total_upnl_ = total_upnl;
  const core::Money eq = balance_ + total_upnl_;
  if (eq > hwm_) hwm_ = eq;
  const core::Money dd = hwm_ - eq;
  if (dd > max_drawdown_) max_drawdown_ = dd;
  mirror_.apply_account_update(balance_, total_upnl_, 0, 0, hwm_);
}

void ExchangeSimulator::sync_position_mirror_(const std::string& asset,
                                              const Holding& h,
                                              core::Price mark,
                                              core::Money realized_pnl,
                                              PositionStatusV1 status) {
  const std::string pos_id = "sim_pos_" + asset;
  const core::Money u = h.qty > 0 ? calc_pnl(h.side, h.avg_entry, mark, h.qty) : 0;
  if (h.qty <= 0) {
    mirror_.erase_position(core::PositionId{pos_id});
  } else {
    account::Position p;
    p.id = core::PositionId{pos_id};
    p.asset = {asset};
    p.side = h.side;
    p.quantity = h.qty;
    p.entry_price = h.avg_entry;
    p.mark_price = mark;
    p.unrealized_pnl = u;
    p.realized_pnl = realized_pnl;
    p.stop_price = h.stop.value_or(0);
    mirror_.upsert_position(std::move(p));
  }

  PositionUpdateV1 pu;
  pu.position_id = pos_id;
  pu.asset_base = asset;
  pu.position_side = h.side == core::PositionSide::Long ? "long" : "short";
  pu.quantity_nano = h.qty;
  pu.entry_price_micro = h.avg_entry;
  pu.mark_price_micro = mark;
  pu.unrealized_pnl_micro = u;
  pu.realized_pnl_micro = realized_pnl;
  pu.status = status;
  pu.at_ns = clock_.now_ns();
  bus_.publish(std::move(pu));
}

void ExchangeSimulator::check_brackets_(const std::string& asset, core::Price mark) {
  if (!cfg_.honor_brackets) return;
  auto it = holdings_.find(asset);
  if (it == holdings_.end() || it->second.qty <= 0) return;
  check_brackets_holding_(it->second, asset, mark);
}

void ExchangeSimulator::check_brackets_holding_(Holding& h, const std::string& asset,
                                                core::Price mark) {
  if (!cfg_.honor_brackets || h.qty <= 0) return;
  const bool is_long = (h.side == core::PositionSide::Long);

  // 1. Evaluate current stop/TP conservatively (stop before TP) BEFORE any trail move.
  const bool hit_stop = h.stop.has_value() && *h.stop > 0 &&
                        (is_long ? mark <= *h.stop : mark >= *h.stop);
  const bool hit_tp = !hit_stop && h.tp.has_value() && *h.tp > 0 &&
                      (is_long ? mark >= *h.tp : mark <= *h.tp);
  if (hit_stop || hit_tp) {
    if (hit_stop) ++stops_hit_;
    if (hit_tp) ++tps_hit_;
    apply_close_fill_(asset, h.qty, mark,
                      hit_stop ? PositionStatusV1::StopLossHit
                               : PositionStatusV1::TakeProfitHit);
    return;
  }

  // 2. Monotonic breakeven promotion & trailing stop ratchet (never widens stop).
  if (h.initial_risk_px <= 0 ||
      (cfg_.breakeven_trigger_r_bps <= 0 && cfg_.trail_distance_r_bps <= 0)) {
    return;
  }

  if (is_long) {
    if (mark > h.best_mark) h.best_mark = mark;
  } else {
    if (mark < h.best_mark || h.best_mark <= 0) h.best_mark = mark;
  }

  const core::Price excursion =
      is_long ? (h.best_mark - h.avg_entry) : (h.avg_entry - h.best_mark);

  if (cfg_.breakeven_trigger_r_bps > 0 && !h.breakeven_armed) {
    const core::Price trigger = static_cast<core::Price>(
        (static_cast<__int128>(h.initial_risk_px) * cfg_.breakeven_trigger_r_bps) / 10000);
    if (excursion >= trigger) {
      const int rt_bps = 2 * (cfg_.taker_fee_bps + cfg_.slippage_bps);
      const core::Price cost_buf = static_cast<core::Price>(
          (static_cast<__int128>(h.avg_entry) * rt_bps) / 10000);
      core::Price be_stop = is_long ? (h.avg_entry + cost_buf) : (h.avg_entry - cost_buf);
      if (is_long && be_stop > mark) be_stop = h.avg_entry;
      if (!is_long && be_stop < mark) be_stop = h.avg_entry;
      if (be_stop > 0 && (!h.stop || (is_long ? be_stop > *h.stop : be_stop < *h.stop))) {
        h.stop = be_stop;
        ++breakeven_moves_;
      }
      h.breakeven_armed = true;
    }
  }

  if (cfg_.trail_distance_r_bps > 0 &&
      (cfg_.breakeven_trigger_r_bps <= 0 || h.breakeven_armed)) {
    const core::Price trail_dist = static_cast<core::Price>(
        (static_cast<__int128>(h.initial_risk_px) * cfg_.trail_distance_r_bps) / 10000);
    const core::Price cand =
        is_long ? (h.best_mark - trail_dist) : (h.best_mark + trail_dist);
    if (cand > 0 && (!h.stop || (is_long ? cand > *h.stop : cand < *h.stop))) {
      h.stop = cand;
      ++trail_updates_;
    }
  }
}

bool ExchangeSimulator::tick(const TickV1& t) {
  Guard g(mu_, cfg_.thread_safe);
  const std::size_t slot_idx = get_or_create_slot_idx_(t.base);
  *asset_slots_[slot_idx].mark_ptr = t.mark_micro;

  const int fills_before = fills_emitted_;
  if (!pending_.empty()) [[unlikely]] {
    release_due_fills_();
  }
  if (cfg_.funding_rate_ppm != 0 && cfg_.funding_interval_s > 0 && t.at_ns > 0) {
    const core::Nanos interval_ns =
        static_cast<core::Nanos>(cfg_.funding_interval_s) * 1'000'000'000LL;
    if (next_funding_ns_ == 0) {
      next_funding_ns_ = ((t.at_ns / interval_ns) + 1) * interval_ns;
    } else if (t.at_ns >= next_funding_ns_) [[unlikely]] {
      accrue_funding_(t.at_ns);
    }
  }
  if (active_holdings_ > 0) {
    Holding* hp = asset_slots_[slot_idx].holding_ptr;
    if (hp && hp->qty > 0) {
      if (cfg_.honor_brackets) {
        check_brackets_holding_(*hp, t.base, t.mark_micro);
      }
      if (hp->qty > 0) {
        const core::Money delta = core::notional(t.mark_micro, hp->qty) - hp->entry_notional;
        const core::Money new_u = (hp->side == core::PositionSide::Long) ? delta : -delta;
        total_upnl_ += (new_u - hp->cached_upnl);
        hp->cached_upnl = new_u;
        const core::Money eq = balance_ + total_upnl_;
        if (eq > hwm_) hwm_ = eq;
        const core::Money dd = hwm_ - eq;
        if (dd > max_drawdown_) max_drawdown_ = dd;
        mirror_.update_position_mark_and_account(
            hp->pos_id, t.mark_micro, new_u, balance_, total_upnl_, 0, 0, hwm_,
            hp->stop.value_or(0));
      }
    }
  }

  if (!cfg_.publish_snapshots) return fills_emitted_ != fills_before;

  AccountSnapshotV1 s;
  s.account_id = cfg_.account_id;
  s.source = "sim";
  s.balance_micro = balance_;
  s.total_unrealized_pnl_micro = mirror_.total_unrealized_pnl();
  s.high_water_mark_micro = hwm_;
  s.has_balance = s.has_upnl = s.has_hwm = true;
  s.at_ns = t.at_ns;

  const int max_buf = std::max(1, cfg_.stale_snapshot_ticks + 1);
  if (max_buf == 1 && cfg_.drop_snapshot_probability <= 0.0 &&
      cfg_.duplicate_snapshot_probability <= 0.0) {
    bus_.publish(std::move(s));
    return true;
  }

  stale_buffer_.push_back(std::move(s));
  while (static_cast<int>(stale_buffer_.size()) >= max_buf) {
    AccountSnapshotV1 pub = std::move(stale_buffer_.front());
    stale_buffer_.pop_front();
    if (cfg_.drop_snapshot_probability > 0.0 &&
        rng01_() < cfg_.drop_snapshot_probability) {
      continue;
    }
    if (cfg_.duplicate_snapshot_probability > 0.0 &&
        rng01_() < cfg_.duplicate_snapshot_probability) {
      bus_.publish(pub);
    }
    bus_.publish(std::move(pub));
  }
  return true;
}

void ExchangeSimulator::release_due_fills_() {
  if (pending_.empty()) return;
  std::size_t write_idx = 0;
  for (std::size_t i = 0; i < pending_.size(); ++i) {
    auto& p = pending_[i];
    if (--p.releases_in <= 0) {
      auto it = last_mark_.find(p.cmd.asset_base);
      if (it == last_mark_.end()) {
        if (write_idx != i) pending_[write_idx] = std::move(p);
        ++write_idx;
        continue;
      }
      const core::Qty fill_qty =
          p.partial ? (p.cmd.quantity_nano / 2) : p.cmd.quantity_nano;
      apply_entry_fill_(p.cmd, fill_qty, it->second);
    } else {
      if (write_idx != i) pending_[write_idx] = std::move(p);
      ++write_idx;
    }
  }
  pending_.resize(write_idx);
}

void ExchangeSimulator::accrue_funding_(core::Nanos now_ns) {
  const core::Nanos interval_ns =
      static_cast<core::Nanos>(cfg_.funding_interval_s) * 1'000'000'000LL;
  if (interval_ns <= 0 || now_ns < next_funding_ns_) return;
  const std::int64_t steps = 1 + (now_ns - next_funding_ns_) / interval_ns;
  next_funding_ns_ += steps * interval_ns;
  if (active_holdings_ <= 0) return;

  bool changed = false;
  for (const auto& [asset, h] : holdings_) {
    if (h.qty <= 0) continue;
    const auto mit = last_mark_.find(asset);
    const core::Price mark = (mit != last_mark_.end()) ? mit->second : h.avg_entry;
    const core::Money notional = core::notional(mark, h.qty);
    const core::Money per_step = static_cast<core::Money>(
        (static_cast<__int128>(notional) * cfg_.funding_rate_ppm) / 1'000'000);
    const core::Money signed_cost =
        (h.side == core::PositionSide::Long) ? (per_step * steps) : -(per_step * steps);
    if (signed_cost != 0) {
      balance_ -= signed_cost;
      total_funding_micro_ += signed_cost;
      changed = true;
    }
  }
  if (changed) {
    recompute_and_sync_mirror_();
  }
}

ExecutionReportV1 ExchangeSimulator::apply_entry_fill_(
    const OrderCommandV1& cmd, core::Qty qty, core::Price mark) {
  const bool is_buy = (cmd.entry_side == "buy");
  const auto side = is_buy ? core::PositionSide::Long : core::PositionSide::Short;
  const core::Price fill_price = apply_slip(mark, is_buy, cfg_.slippage_bps);
  const core::Money notional = core::notional(fill_price, qty);
  const core::Money fee = fee_for(notional, cfg_.taker_fee_bps);
  balance_ -= fee;
  total_fees_ += fee;

  auto& h = holdings_[cmd.asset_base];
  if (h.pos_id.empty()) h.pos_id = "sim_pos_" + cmd.asset_base;
  asset_slots_[get_or_create_slot_idx_(cmd.asset_base)].holding_ptr = &h;
  PositionStatusV1 pos_status = PositionStatusV1::Opened;
  core::Money realized = 0;

  if (h.qty == 0) {
    ++active_holdings_;
    h.side = side;
    h.qty = qty;
    h.avg_entry = fill_price;
    h.entry_notional = notional;
    h.best_mark = fill_price;
    h.breakeven_armed = false;
    h.stop = cmd.stop_trigger_price_micro;
    h.tp = cmd.tp_price_micro;
    h.initial_risk_px = 0;
    if (h.stop && *h.stop > 0) {
      const core::Price gap =
          (side == core::PositionSide::Long) ? (fill_price - *h.stop) : (*h.stop - fill_price);
      if (gap > 0) h.initial_risk_px = gap;
    }
  } else if (h.side == side) {
    const core::Money prev_notional = core::notional(h.avg_entry, h.qty);
    h.qty += qty;
    h.avg_entry = static_cast<core::Price>(
        (static_cast<__int128>(prev_notional + notional) * core::kNanoPerUnit) / h.qty);
    h.entry_notional = core::notional(h.avg_entry, h.qty);
    if (cmd.stop_trigger_price_micro) h.stop = cmd.stop_trigger_price_micro;
    if (cmd.tp_price_micro) h.tp = cmd.tp_price_micro;
    pos_status = PositionStatusV1::Updated;
  } else {
    // Reducing or flipping an opposite-side position.
    const core::Qty closed = std::min(h.qty, qty);
    realized = calc_pnl(h.side, h.avg_entry, fill_price, closed);
    balance_ += realized;
    ++closes_emitted_;
    if (realized > 0) {
      ++wins_emitted_;
      gross_profit_ += realized;
      current_loss_streak_ = 0;
    } else if (realized < 0) {
      ++losses_emitted_;
      gross_loss_ += -realized;
      if (++current_loss_streak_ > max_consecutive_losses_) {
        max_consecutive_losses_ = current_loss_streak_;
      }
    }
    const core::Qty rem = qty - closed;
    h.qty -= closed;
    if (h.qty == 0 && rem > 0) {
      h.side = side;
      h.qty = rem;
      h.avg_entry = fill_price;
      h.entry_notional = core::notional(fill_price, rem);
      h.best_mark = fill_price;
      h.breakeven_armed = false;
      h.stop = cmd.stop_trigger_price_micro;
      h.tp = cmd.tp_price_micro;
      h.initial_risk_px = 0;
      if (h.stop && *h.stop > 0) {
        const core::Price gap =
            (side == core::PositionSide::Long) ? (fill_price - *h.stop) : (*h.stop - fill_price);
        if (gap > 0) h.initial_risk_px = gap;
      }
      pos_status = PositionStatusV1::Opened;
    } else if (h.qty == 0) {
      --active_holdings_;
      h.avg_entry = 0;
      h.entry_notional = 0;
      h.cached_upnl = 0;
      h.initial_risk_px = 0;
      h.best_mark = 0;
      h.breakeven_armed = false;
      h.stop.reset();
      h.tp.reset();
      pos_status = PositionStatusV1::Closed;
    } else {
      h.entry_notional = core::notional(h.avg_entry, h.qty);
      pos_status = PositionStatusV1::Updated;
    }
  }

  FillV1 f;
  f.trade_id = "sim_trade_" + std::to_string(fills_emitted_++);
  f.order_id = cmd.command_uuid;
  f.position_id = "sim_pos_" + cmd.asset_base;
  f.asset_base = cmd.asset_base;
  f.side = cmd.entry_side;
  f.quantity_nano = qty;
  f.price_micro = fill_price;
  f.mark_price_at_order_micro = mark;
  f.fee_micro = fee;
  f.slippage_micro = is_buy ? (fill_price - mark) : (mark - fill_price);
  f.at_ns = clock_.now_ns();
  bus_.publish(std::move(f));

  sync_position_mirror_(cmd.asset_base, h, mark, realized, pos_status);
  recompute_and_sync_mirror_();

  ExecutionReportV1 r;
  r.command_uuid = cmd.command_uuid;
  r.intent_uuid = cmd.intent_uuid;
  r.status = (qty < cmd.quantity_nano) ? ExecutionStatusV1::PartiallyFilled
                                       : ExecutionStatusV1::Filled;
  r.filled_quantity_nano = qty;
  r.average_fill_price_micro = fill_price;
  r.fee_micro = fee;
  r.at_ns = clock_.now_ns();
  return r;
}

ExecutionReportV1 ExchangeSimulator::apply_close_fill_(
    const std::string& asset, core::Qty req_qty, core::Price mark,
    PositionStatusV1 status) {
  ExecutionReportV1 r;
  r.at_ns = clock_.now_ns();
  auto it = holdings_.find(asset);
  if (it == holdings_.end() || it->second.qty <= 0) {
    r.status = ExecutionStatusV1::Cancelled;
    r.detail = "already_flat";
    return r;
  }

  auto& h = it->second;
  const core::Qty close_qty = std::min(req_qty, h.qty);
  const bool exit_is_buy = (h.side == core::PositionSide::Short);
  const core::Price fill_price = apply_slip(mark, exit_is_buy, cfg_.slippage_bps);
  const core::Money exit_notional = core::notional(fill_price, close_qty);
  const core::Money fee = fee_for(exit_notional, cfg_.taker_fee_bps);
  const core::Money realized = calc_pnl(h.side, h.avg_entry, fill_price, close_qty);

  balance_ += realized - fee;
  total_fees_ += fee;
  h.qty -= close_qty;
  ++closes_emitted_;
  if (realized > 0) {
    ++wins_emitted_;
    gross_profit_ += realized;
    current_loss_streak_ = 0;
  } else if (realized < 0) {
    ++losses_emitted_;
    gross_loss_ += -realized;
    if (++current_loss_streak_ > max_consecutive_losses_) {
      max_consecutive_losses_ = current_loss_streak_;
    }
  }

  if (h.qty == 0) {
    --active_holdings_;
    h.avg_entry = 0;
    h.entry_notional = 0;
    h.cached_upnl = 0;
    h.initial_risk_px = 0;
    h.best_mark = 0;
    h.breakeven_armed = false;
    h.stop.reset();
    h.tp.reset();
  } else {
    h.entry_notional = core::notional(h.avg_entry, h.qty);
  }

  FillV1 f;
  f.trade_id = "sim_trade_" + std::to_string(fills_emitted_++);
  f.position_id = "sim_pos_" + asset;
  f.asset_base = asset;
  f.side = exit_is_buy ? "buy" : "sell";
  f.quantity_nano = close_qty;
  f.price_micro = fill_price;
  f.mark_price_at_order_micro = mark;
  f.fee_micro = fee;
  f.slippage_micro = exit_is_buy ? (fill_price - mark) : (mark - fill_price);
  f.at_ns = r.at_ns;
  bus_.publish(std::move(f));

  sync_position_mirror_(asset, h, mark, realized,
                        h.qty == 0 ? status : PositionStatusV1::Updated);
  recompute_and_sync_mirror_();

  r.status = ExecutionStatusV1::Filled;
  r.filled_quantity_nano = close_qty;
  r.average_fill_price_micro = fill_price;
  r.fee_micro = fee;
  return r;
}

void ExchangeSimulator::publish_account_snapshot_(const char* source) {
  AccountSnapshotV1 s;
  s.account_id = cfg_.account_id;
  s.source = source;
  s.balance_micro = balance_;
  s.total_unrealized_pnl_micro = mirror_.total_unrealized_pnl();
  s.high_water_mark_micro = hwm_;
  s.has_balance = s.has_upnl = s.has_hwm = true;
  s.at_ns = clock_.now_ns();
  bus_.publish(std::move(s));
}

ExecutionReportV1 ExchangeSimulator::place(const OrderCommandV1& cmd) {
  Guard g(mu_, cfg_.thread_safe);
  ExecutionReportV1 r;
  r.command_uuid = cmd.command_uuid;
  r.intent_uuid = cmd.intent_uuid;
  r.at_ns = clock_.now_ns();

  if (cfg_.rate_limit_probability > 0.0 && rng01_() < cfg_.rate_limit_probability) {
    r.status = ExecutionStatusV1::NetworkError;
    r.detail = "sim_429";
    ++rejections_emitted_;
    return r;
  }
  if (cfg_.rejection_probability > 0.0 && rng01_() < cfg_.rejection_probability) {
    r.status = ExecutionStatusV1::RejectedNotLive;
    r.detail = "sim_rejected";
    ++rejections_emitted_;
    return r;
  }
  if (cfg_.fill_skip_probability > 0.0 && rng01_() < cfg_.fill_skip_probability) {
    r.status = ExecutionStatusV1::Accepted;
    r.detail = "sim_skipped_fill";
    return r;
  }

  const bool partial =
      cfg_.partial_fill_probability > 0.0 && rng01_() < cfg_.partial_fill_probability;
  if (cfg_.fill_latency_ticks <= 0) {
    auto it = last_mark_.find(cmd.asset_base);
    if (it != last_mark_.end()) {
      const core::Qty fill_qty = partial ? (cmd.quantity_nano / 2) : cmd.quantity_nano;
      return apply_entry_fill_(cmd, fill_qty, it->second);
    }
  }

  pending_.push_back({cmd, std::max(1, cfg_.fill_latency_ticks), partial});
  r.status = ExecutionStatusV1::Accepted;
  return r;
}

ExecutionReportV1 ExchangeSimulator::cancel_all() {
  Guard g(mu_, cfg_.thread_safe);
  pending_.clear();
  ExecutionReportV1 r;
  r.status = ExecutionStatusV1::Cancelled;
  r.detail = "sim_cancel_all";
  r.at_ns = clock_.now_ns();
  return r;
}

ExecutionReportV1 ExchangeSimulator::close(const std::string& asset_base,
                                           const std::string& /*position_side*/,
                                           core::Qty quantity_nano) {
  Guard g(mu_, cfg_.thread_safe);
  auto it = last_mark_.find(asset_base);
  if (it == last_mark_.end()) {
    // If no tick mark arrived yet, fall back to position entry price if present.
    auto hit = holdings_.find(asset_base);
    if (hit != holdings_.end() && hit->second.avg_entry > 0) {
      return apply_close_fill_(asset_base, quantity_nano, hit->second.avg_entry,
                               PositionStatusV1::Closed);
    }
    ExecutionReportV1 r;
    r.status = ExecutionStatusV1::NetworkError;
    r.detail = "no mark";
    r.at_ns = clock_.now_ns();
    return r;
  }
  return apply_close_fill_(asset_base, quantity_nano, it->second,
                           PositionStatusV1::Closed);
}

void ExchangeSimulator::close_all_at_mark() {
  Guard g(mu_, cfg_.thread_safe);
  std::vector<std::pair<std::string, core::Qty>> open;
  for (const auto& [asset, h] : holdings_) {
    if (h.qty > 0) open.emplace_back(asset, h.qty);
  }
  for (const auto& [asset, qty] : open) {
    auto it = last_mark_.find(asset);
    const core::Price px =
        (it != last_mark_.end()) ? it->second : holdings_[asset].avg_entry;
    apply_close_fill_(asset, qty, px, PositionStatusV1::Closed);
  }
}

}  // namespace quicktrade::sim
