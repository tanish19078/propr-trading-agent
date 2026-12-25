// donchian_breakout - turtle channel breakout with optional fee-hurdle & ER regime gate.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "quicktrade/strategy/strategy.h"

namespace quicktrade::strategy {

namespace {

using core::Price;
using core::Qty;
using schemas::v1::IntentKindV1;
using schemas::v1::IntentV1;

struct Params {
  std::string asset_base{"BTC"};
  int channel_window{200};
  int stop_frac_bps{5000};
  int tp_to_stop_x{200};
  int min_width_bps{10};
  int min_tp_bps{0};
  int min_efficiency_bps{0};
  Qty quantity_nano{0};  // 0 = delegate full headroom sizing to RiskEngine
  int cooldown_ticks{30};
};

class DonchianBreakout final : public Strategy {
 public:
  const char* name() const override { return "donchian_breakout"; }
  void set_asset_base(std::string_view asset) override { params_.asset_base = std::string(asset); }

  bool on_init(const std::string& params_path) override {
    try {
      auto y = YAML::LoadFile(params_path);
      params_.asset_base = y["asset_base"].as<std::string>(params_.asset_base);
      params_.channel_window = y["channel_window"].as<int>(params_.channel_window);
      params_.stop_frac_bps = y["stop_frac_bps"].as<int>(params_.stop_frac_bps);
      params_.tp_to_stop_x = y["tp_to_stop_x"].as<int>(params_.tp_to_stop_x);
      params_.min_width_bps = y["min_width_bps"].as<int>(params_.min_width_bps);
      if (y["min_tp_bps"]) params_.min_tp_bps = y["min_tp_bps"].as<int>();
      if (y["min_efficiency_bps"]) {
        params_.min_efficiency_bps = y["min_efficiency_bps"].as<int>();
      }
      params_.quantity_nano =
          static_cast<Qty>(y["quantity_nano"].as<long long>(params_.quantity_nano));
      params_.cooldown_ticks = y["cooldown_ticks"].as<int>(params_.cooldown_ticks);
    } catch (const std::exception&) {
      return false;
    }
    return params_.channel_window > 1;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    ++ticks_since_last_entry_;
    const auto* st = snap.find_asset(params_.asset_base);
    if (!st) return std::nullopt;
    const auto& q = st->recent_marks;
    const auto w = static_cast<std::size_t>(params_.channel_window);
    if (q.size() < w + 1) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    if (params_.min_efficiency_bps > 0 &&
        !q.efficiency_at_least(w, params_.min_efficiency_bps)) {
      return std::nullopt;
    }

    const std::uint64_t now_seq = q.total_pushes();
    const std::uint64_t win_start = now_seq - w;
    if (last_seq_ + 1 == now_seq && hi_seq_ >= win_start && lo_seq_ >= win_start) {
      const Price entering = q[q.size() - 2];
      const std::uint64_t entering_seq = now_seq - 1;
      if (entering >= cached_hi_) {
        cached_hi_ = entering;
        hi_seq_ = entering_seq;
      }
      if (entering <= cached_lo_) {
        cached_lo_ = entering;
        lo_seq_ = entering_seq;
      }
    } else {
      const auto prior = q.span_last(w + 1).first(w);
      cached_hi_ = 0;
      cached_lo_ = std::numeric_limits<Price>::max();
      for (std::size_t idx = 0; idx < w; ++idx) {
        const Price v = prior[idx];
        const std::uint64_t seq = win_start + idx;
        if (v >= cached_hi_) {
          cached_hi_ = v;
          hi_seq_ = seq;
        }
        if (v <= cached_lo_) {
          cached_lo_ = v;
          lo_seq_ = seq;
        }
      }
    }
    last_seq_ = now_seq;

    const Price hi = cached_hi_;
    const Price lo = cached_lo_;
    const Price mark_i = st->mark;
    const bool long_ok = mark_i > hi;
    const bool short_ok = mark_i < lo;
    if (!long_ok && !short_ok) return std::nullopt;

    const double mark = static_cast<double>(mark_i);
    const double width = static_cast<double>(hi - lo);
    const double width_bps = (width / std::max(mark, 1.0)) * 10000.0;
    if (width_bps < params_.min_width_bps) return std::nullopt;

    const double stop_dist = width * (params_.stop_frac_bps * 0.0001);
    const double tp_dist = stop_dist * (params_.tp_to_stop_x * 0.01);
    if (params_.min_tp_bps > 0 &&
        (tp_dist / std::max(mark, 1.0)) * 10000.0 < params_.min_tp_bps) {
      return std::nullopt;
    }

    ticks_since_last_entry_ = 0;
    return make_intent_(snap.at_ns, long_ok, mark, stop_dist, tp_dist);
  }

 private:
  IntentV1 make_intent_(core::Nanos at_ns, bool is_long, double mark,
                        double stop_dist, double tp_dist) const {
    IntentV1 i;
    i.strategy_name = name();
    i.kind = is_long ? IntentKindV1::OpenLong : IntentKindV1::OpenShort;
    i.asset_base = params_.asset_base;
    i.quantity_nano = params_.quantity_nano;
    i.suggested_entry_price_micro = static_cast<Price>(mark);

    const double stop = is_long ? mark - stop_dist : mark + stop_dist;
    const double tp = is_long ? mark + tp_dist : mark - tp_dist;
    i.stop_loss_price_micro = static_cast<Price>(std::max(stop, 1.0));
    i.take_profit_price_micro = static_cast<Price>(std::max(tp, 1.0));
    i.emitted_at_ns = at_ns;
    return i;
  }

  Params params_;
  int ticks_since_last_entry_{1 << 20};
  Price cached_hi_{0};
  Price cached_lo_{std::numeric_limits<Price>::max()};
  std::uint64_t hi_seq_{0};
  std::uint64_t lo_seq_{0};
  std::uint64_t last_seq_{0};
};

}  // namespace

std::unique_ptr<Strategy> make_donchian() {
  return std::make_unique<DonchianBreakout>();
}

}  // namespace quicktrade::strategy
