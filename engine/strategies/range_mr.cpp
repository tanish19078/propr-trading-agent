// range_mr - Bollinger fade with realised-vol, fee-hurdle, and efficiency-ratio gates.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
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
  int bband_window{200};
  int bband_stdev_x{100};  // 100 = 1.0 stdev
  int take_profit_to_mid_bps{5};
  int hard_stop_outer_band_bps{50};
  int stop_stdev_x{0};  // >0 places stop at (stop_stdev_x * 0.01) * stdev beyond outer band
  Qty quantity_nano{0};  // 0 = delegate full headroom sizing to RiskEngine
  int realised_vol_max_bps{35};
  int min_tp_bps{0};            // skip entries whose expected reward < min_tp_bps
  int max_efficiency_bps{10000};  // skip trending regimes (ER * 10000 > ceiling)
  int cooldown_ticks{60};
};

constexpr double bps(double v) noexcept { return v * 0.0001; }

class RangeMR final : public Strategy {
 public:
  const char* name() const override { return "range_mr"; }
  void set_asset_base(std::string_view asset) override { params_.asset_base = std::string(asset); }

  bool on_init(const std::string& params_path) override {
    try {
      auto y = YAML::LoadFile(params_path);
      params_.asset_base = y["asset_base"].as<std::string>(params_.asset_base);
      params_.bband_window = y["bband_window"].as<int>(params_.bband_window);
      params_.bband_stdev_x = y["bband_stdev_x"].as<int>(params_.bband_stdev_x);
      params_.take_profit_to_mid_bps =
          y["take_profit_to_mid_bps"].as<int>(params_.take_profit_to_mid_bps);
      params_.hard_stop_outer_band_bps =
          y["hard_stop_outer_band_bps"].as<int>(params_.hard_stop_outer_band_bps);
      if (y["stop_stdev_x"]) params_.stop_stdev_x = y["stop_stdev_x"].as<int>();
      params_.quantity_nano =
          static_cast<Qty>(y["quantity_nano"].as<long long>(params_.quantity_nano));
      params_.realised_vol_max_bps =
          y["realised_vol_max_bps"].as<int>(params_.realised_vol_max_bps);
      if (y["min_tp_bps"]) params_.min_tp_bps = y["min_tp_bps"].as<int>();
      if (y["max_efficiency_bps"]) {
        params_.max_efficiency_bps = y["max_efficiency_bps"].as<int>();
      }
      params_.cooldown_ticks = y["cooldown_ticks"].as<int>(params_.cooldown_ticks);
    } catch (const std::exception&) {
      return false;
    }
    return params_.bband_window > 1;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    const auto* st = snap.find_asset(params_.asset_base);
    if (!st) return std::nullopt;
    const auto& state = *st;
    const auto window = static_cast<std::size_t>(params_.bband_window);
    if (state.recent_marks.size() < window) return std::nullopt;

    ++ticks_since_last_entry_;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    if (params_.max_efficiency_bps < 10000 && state.recent_marks.size() > window &&
        !state.recent_marks.efficiency_at_most(window, params_.max_efficiency_bps)) {
      return std::nullopt;
    }

    // O(1) exact integer rolling mean & __int128 variance (skip sqrt on 99.5% of ticks).
    const double mean =
        static_cast<double>(state.recent_marks.sum_last(window)) /
        static_cast<double>(window);
    const double var = state.recent_marks.variance_last(window);

    const double max_stdev =
        std::max(mean, 1.0) * (params_.realised_vol_max_bps * 0.0001);
    if (var > max_stdev * max_stdev) return std::nullopt;

    const double mult = params_.bband_stdev_x * 0.01;
    const double mark = static_cast<double>(state.mark);
    const double diff = mark - mean;
    if (diff * diff < (mult * mult) * var) return std::nullopt;

    const double stdev = std::sqrt(var);
    const double upper = mean + mult * stdev;
    const double lower = mean - mult * stdev;

    if (mark <= lower) {
      const double tp = mean * (1.0 - bps(params_.take_profit_to_mid_bps));
      if (params_.min_tp_bps > 0 &&
          ((tp - mark) / std::max(mark, 1.0)) * 10000.0 < params_.min_tp_bps) {
        return std::nullopt;
      }
      ticks_since_last_entry_ = 0;
      return make_intent_(snap.at_ns, true, mark, tp, lower, stdev);
    }
    if (mark >= upper) {
      const double tp = mean * (1.0 + bps(params_.take_profit_to_mid_bps));
      if (params_.min_tp_bps > 0 &&
          ((mark - tp) / std::max(mark, 1.0)) * 10000.0 < params_.min_tp_bps) {
        return std::nullopt;
      }
      ticks_since_last_entry_ = 0;
      return make_intent_(snap.at_ns, false, mark, tp, upper, stdev);
    }
    return std::nullopt;
  }

 private:
  IntentV1 make_intent_(core::Nanos at_ns, bool is_long, double mark,
                        double tp, double outer, double stdev) const {
    IntentV1 i;
    i.strategy_name = name();
    i.kind = is_long ? IntentKindV1::OpenLong : IntentKindV1::OpenShort;
    i.asset_base = params_.asset_base;
    i.quantity_nano = params_.quantity_nano;
    i.suggested_entry_price_micro = static_cast<Price>(mark);
    const double stop =
        params_.stop_stdev_x > 0
            ? (is_long ? outer - (params_.stop_stdev_x * 0.01) * stdev
                       : outer + (params_.stop_stdev_x * 0.01) * stdev)
            : (is_long ? outer * (1.0 - bps(params_.hard_stop_outer_band_bps))
                       : outer * (1.0 + bps(params_.hard_stop_outer_band_bps)));
    i.stop_loss_price_micro = static_cast<Price>(std::max(stop, 1.0));
    i.take_profit_price_micro = static_cast<Price>(std::max(tp, 1.0));
    i.emitted_at_ns = at_ns;
    return i;
  }

  Params params_;
  int ticks_since_last_entry_{1 << 20};
};

}  // namespace

std::unique_ptr<Strategy> make_range_mr() { return std::make_unique<RangeMR>(); }

}  // namespace quicktrade::strategy
