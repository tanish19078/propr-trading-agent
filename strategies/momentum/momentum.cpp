// momentum - O(1) prefix-sum MA + ATR + breakout with optional fee-hurdle & ER gate.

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
  int fast_ma{50};
  int slow_ma{200};
  int breakout_window{100};
  int atr_window{100};
  int atr_stop_x{200};    // 100 = 1.0 ATR
  int tp_to_stop_x{150};  // 150 = 1.5R
  int min_vol_bps{8};
  int min_tp_bps{0};
  int min_efficiency_bps{0};
  Qty quantity_nano{1'000'000};
  int cooldown_ticks{30};
};

class Momentum final : public Strategy {
 public:
  const char* name() const override { return "momentum"; }

  bool on_init(const std::string& params_path) override {
    try {
      auto y = YAML::LoadFile(params_path);
      params_.asset_base = y["asset_base"].as<std::string>(params_.asset_base);
      params_.fast_ma = y["fast_ma"].as<int>(params_.fast_ma);
      params_.slow_ma = y["slow_ma"].as<int>(params_.slow_ma);
      params_.breakout_window = y["breakout_window"].as<int>(params_.breakout_window);
      params_.atr_window = y["atr_window"].as<int>(params_.atr_window);
      params_.atr_stop_x = y["atr_stop_x"].as<int>(params_.atr_stop_x);
      params_.tp_to_stop_x = y["tp_to_stop_x"].as<int>(params_.tp_to_stop_x);
      params_.min_vol_bps = y["min_vol_bps"].as<int>(params_.min_vol_bps);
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
    return params_.fast_ma > 0 && params_.fast_ma < params_.slow_ma &&
           params_.breakout_window > 0 && params_.atr_window > 0;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    ++ticks_since_last_entry_;
    const auto it = snap.by_base.find(std::string_view{params_.asset_base});
    if (it == snap.by_base.end()) return std::nullopt;
    const auto& q = it->second.recent_marks;
    const auto need = static_cast<std::size_t>(
        std::max({params_.slow_ma, params_.breakout_window, params_.atr_window}));
    if (q.size() < need + 1) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    const Price mark_i = it->second.mark;
    const double mark = static_cast<double>(mark_i);

    // O(1) ATR via cumulative abs-diff prefix sum.
    const double atr = static_cast<double>(
                           q.abs_diff_sum_last(static_cast<std::size_t>(params_.atr_window))) /
                       static_cast<double>(params_.atr_window);
    const double vol_bps = (atr / std::max(mark, 1.0)) * 10000.0;
    if (vol_bps < params_.min_vol_bps) return std::nullopt;

    if (params_.min_efficiency_bps > 0) {
      const double er_bps =
          q.efficiency_ratio(static_cast<std::size_t>(params_.slow_ma)) * 10000.0;
      if (er_bps < params_.min_efficiency_bps) return std::nullopt;
    }

    // O(1) fast vs slow SMA comparison via exact 128-bit cross-multiply.
    const auto fast_n = static_cast<std::size_t>(params_.fast_ma);
    const auto slow_n = static_cast<std::size_t>(params_.slow_ma);
    const __int128 lhs = static_cast<__int128>(q.sum_last(fast_n)) * static_cast<__int128>(slow_n);
    const __int128 rhs = static_cast<__int128>(q.sum_last(slow_n)) * static_cast<__int128>(fast_n);
    if (lhs == rhs) return std::nullopt;
    const bool trend_up = (lhs > rhs);

    const double stop_dist = atr * (params_.atr_stop_x * 0.01);
    const double tp_dist = stop_dist * (params_.tp_to_stop_x * 0.01);
    if (params_.min_tp_bps > 0 &&
        (tp_dist / std::max(mark, 1.0)) * 10000.0 < params_.min_tp_bps) {
      return std::nullopt;
    }

    const auto bw = static_cast<std::size_t>(params_.breakout_window);
    const auto prior = q.span_last(bw + 1).first(bw);
    if (trend_up) {
      Price hi = 0;
      for (Price v : prior) hi = std::max(hi, v);
      if (mark_i <= hi) return std::nullopt;
    } else {
      Price lo = std::numeric_limits<Price>::max();
      for (Price v : prior) lo = std::min(lo, v);
      if (mark_i >= lo) return std::nullopt;
    }

    ticks_since_last_entry_ = 0;
    return make_intent_(snap.at_ns, trend_up, mark, stop_dist, tp_dist);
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

std::unique_ptr<Strategy> make_momentum() { return std::make_unique<Momentum>(); }

}  // namespace propr::strategy
