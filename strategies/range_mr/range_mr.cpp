// range_mr - Bollinger fade with a realised-volatility gate.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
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
  int bband_window{200};
  int bband_stdev_x{100};  // 100 = 1.0 stdev
  int take_profit_to_mid_bps{5};
  int hard_stop_outer_band_bps{50};
  Qty quantity_nano{1'000'000};
  int realised_vol_max_bps{35};
  int cooldown_ticks{60};
};

constexpr double bps(double v) noexcept { return v * 0.0001; }

class RangeMR final : public Strategy {
 public:
  const char* name() const override { return "range_mr"; }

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
      params_.quantity_nano =
          static_cast<Qty>(y["quantity_nano"].as<long long>(params_.quantity_nano));
      params_.realised_vol_max_bps =
          y["realised_vol_max_bps"].as<int>(params_.realised_vol_max_bps);
      params_.cooldown_ticks = y["cooldown_ticks"].as<int>(params_.cooldown_ticks);
    } catch (const std::exception&) {
      return false;
    }
    return params_.bband_window > 1;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    const auto it = snap.by_base.find(std::string_view{params_.asset_base});
    if (it == snap.by_base.end()) return std::nullopt;
    const auto& state = it->second;
    const auto window = static_cast<std::size_t>(params_.bband_window);
    if (state.recent_marks.size() < window) return std::nullopt;

    const auto slice = state.recent_marks.span_last(window);
    std::int64_t sum = 0;
    for (Price v : slice) sum += v;
    const double inv_w = 1.0 / static_cast<double>(window);
    const double mean = static_cast<double>(sum) * inv_w;

    double variance = 0.0;
    for (Price v : slice) {
      const double d = static_cast<double>(v) - mean;
      variance += d * d;
    }
    const double stdev = std::sqrt(variance * inv_w);

    const double realised_bps = (stdev / std::max(mean, 1.0)) * 10000.0;
    if (realised_bps > params_.realised_vol_max_bps) {
      ++ticks_since_last_entry_;
      return std::nullopt;
    }

    const double mult = params_.bband_stdev_x * 0.01;
    const double upper = mean + mult * stdev;
    const double lower = mean - mult * stdev;
    const double mark = static_cast<double>(state.mark);

    ++ticks_since_last_entry_;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    if (mark <= lower) {
      ticks_since_last_entry_ = 0;
      return make_intent_(snap.at_ns, true, mark, mean, lower);
    }
    if (mark >= upper) {
      ticks_since_last_entry_ = 0;
      return make_intent_(snap.at_ns, false, mark, mean, upper);
    }
    return std::nullopt;
  }

 private:
  IntentV1 make_intent_(core::Nanos at_ns, bool is_long, double mark,
                        double mean, double outer) const {
    IntentV1 i;
    i.strategy_name = name();
    i.kind = is_long ? IntentKindV1::OpenLong : IntentKindV1::OpenShort;
    i.asset_base = params_.asset_base;
    i.quantity_nano = params_.quantity_nano;
    i.suggested_entry_price_micro = static_cast<Price>(mark);
    const double stop = is_long
                            ? outer * (1.0 - bps(params_.hard_stop_outer_band_bps))
                            : outer * (1.0 + bps(params_.hard_stop_outer_band_bps));
    const double tp = is_long
                          ? mean * (1.0 - bps(params_.take_profit_to_mid_bps))
                          : mean * (1.0 + bps(params_.take_profit_to_mid_bps));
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

}  // namespace propr::strategy
