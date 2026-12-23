// momentum - trend following with breakout confirm and volatility-scaled stop.

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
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

    const Price mark_i = it->second.mark;
    const double mark = static_cast<double>(mark_i);
    const double atr = atr_last_(q, static_cast<std::size_t>(params_.atr_window));
    const double vol_bps = (atr / std::max(mark, 1.0)) * 10000.0;
    if (vol_bps < params_.min_vol_bps) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    const double fast = mean_last_(q, static_cast<std::size_t>(params_.fast_ma));
    const double slow = mean_last_(q, static_cast<std::size_t>(params_.slow_ma));

    const auto bw = static_cast<std::size_t>(params_.breakout_window);
    const auto prior = q.span_last(bw + 1).first(bw);
    Price hi = 0;
    Price lo = std::numeric_limits<Price>::max();
    for (Price v : prior) {
      hi = std::max(hi, v);
      lo = std::min(lo, v);
    }

    const bool long_ok = fast > slow && mark_i > hi;
    const bool short_ok = fast < slow && mark_i < lo;
    if (!long_ok && !short_ok) return std::nullopt;

    ticks_since_last_entry_ = 0;
    return make_intent_(snap.at_ns, long_ok, mark, atr);
  }

 private:
  static double mean_last_(const PriceRing& q, std::size_t n) noexcept {
    std::int64_t sum = 0;
    for (Price v : q.span_last(n)) sum += v;
    return static_cast<double>(sum) / static_cast<double>(n);
  }

  static double atr_last_(const PriceRing& q, std::size_t n) noexcept {
    const auto s = q.span_last(n + 1);
    std::int64_t sum = 0;
    for (std::size_t i = 1; i <= n; ++i) {
      const Price diff = s[i] - s[i - 1];
      sum += diff >= 0 ? diff : -diff;
    }
    return static_cast<double>(sum) / static_cast<double>(n);
  }

  IntentV1 make_intent_(core::Nanos at_ns, bool is_long, double mark,
                        double atr) const {
    IntentV1 i;
    i.strategy_name = name();
    i.kind = is_long ? IntentKindV1::OpenLong : IntentKindV1::OpenShort;
    i.asset_base = params_.asset_base;
    i.quantity_nano = params_.quantity_nano;
    i.suggested_entry_price_micro = static_cast<Price>(mark);

    const double stop_dist = atr * (params_.atr_stop_x * 0.01);
    const double tp_dist = stop_dist * (params_.tp_to_stop_x * 0.01);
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
