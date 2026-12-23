// donchian_breakout - turtle channel breakout with optional fee-hurdle & ER regime gate.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "propr/strategy/strategy.h"

namespace propr::strategy {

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
  Qty quantity_nano{1'000'000};
  int cooldown_ticks{30};
};

class DonchianBreakout final : public Strategy {
 public:
  const char* name() const override { return "donchian_breakout"; }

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
    const auto it = snap.by_base.find(std::string_view{params_.asset_base});
    if (it == snap.by_base.end()) return std::nullopt;
    const auto& q = it->second.recent_marks;
    const auto w = static_cast<std::size_t>(params_.channel_window);
    if (q.size() < w + 1) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    if (params_.min_efficiency_bps > 0) {
      const double er_bps = q.efficiency_ratio(w) * 10000.0;
      if (er_bps < params_.min_efficiency_bps) return std::nullopt;
    }

    const auto prior = q.span_last(w + 1).first(w);
    Price hi = 0;
    Price lo = std::numeric_limits<Price>::max();
    for (Price v : prior) {
      hi = std::max(hi, v);
      lo = std::min(lo, v);
    }

    const Price mark_i = it->second.mark;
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
};

}  // namespace

std::unique_ptr<Strategy> make_donchian() {
  return std::make_unique<DonchianBreakout>();
}

}  // namespace propr::strategy
