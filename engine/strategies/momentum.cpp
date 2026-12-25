// momentum - O(1) prefix-sum MA + ATR + breakout with optional fee-hurdle & ER gate.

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
  int fast_ma{50};
  int slow_ma{200};
  int breakout_window{100};
  int atr_window{100};
  int atr_stop_x{200};    // 100 = 1.0 ATR
  int tp_to_stop_x{150};  // 150 = 1.5R
  int min_vol_bps{8};
  int min_tp_bps{0};
  int min_efficiency_bps{0};
  Qty quantity_nano{0};  // 0 = delegate full headroom sizing to RiskEngine
  int cooldown_ticks{30};
};

class Momentum final : public Strategy {
 public:
  const char* name() const override { return "momentum"; }
  void set_asset_base(std::string_view asset) override { params_.asset_base = std::string(asset); }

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
    const auto* st = snap.find_asset(params_.asset_base);
    if (!st) return std::nullopt;
    const auto& q = st->recent_marks;
    const auto need = static_cast<std::size_t>(
        std::max({params_.slow_ma, params_.breakout_window, params_.atr_window}));
    if (q.size() < need + 1) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    const Price mark_i = st->mark;
    const Price safe_mark_i = std::max<Price>(mark_i, 1);

    // O(1) integer volatility & Efficiency-Ratio gates (zero float / zero division).
    const std::int64_t abs_sum =
        q.abs_diff_sum_last(static_cast<std::size_t>(params_.atr_window));
    if (static_cast<__int128>(abs_sum) * 10000 <
        static_cast<__int128>(safe_mark_i) * params_.min_vol_bps * params_.atr_window) {
      return std::nullopt;
    }

    if (params_.min_efficiency_bps > 0 &&
        !q.efficiency_at_least(static_cast<std::size_t>(params_.slow_ma),
                               params_.min_efficiency_bps)) {
      return std::nullopt;
    }

    // O(1) fast vs slow SMA comparison via exact 128-bit cross-multiply.
    const auto fast_n = static_cast<std::size_t>(params_.fast_ma);
    const auto slow_n = static_cast<std::size_t>(params_.slow_ma);
    const __int128 lhs = static_cast<__int128>(q.sum_last(fast_n)) * static_cast<__int128>(slow_n);
    const __int128 rhs = static_cast<__int128>(q.sum_last(slow_n)) * static_cast<__int128>(fast_n);
    if (lhs == rhs) return std::nullopt;
    const bool trend_up = (lhs > rhs);

    // Integer fee-hurdle check: (abs_sum / atr_w) * (atr_stop_x / 100) * (tp_to_stop_x / 100) / mark * 10000 >= min_tp_bps
    // Simplifies exactly to: abs_sum * atr_stop_x * tp_to_stop_x >= mark * min_tp_bps * atr_window.
    if (params_.min_tp_bps > 0 &&
        static_cast<__int128>(abs_sum) * params_.atr_stop_x * params_.tp_to_stop_x <
            static_cast<__int128>(safe_mark_i) * params_.min_tp_bps * params_.atr_window) {
      return std::nullopt;
    }

    const auto bw = static_cast<std::size_t>(params_.breakout_window);
    const std::uint64_t now_seq = q.total_pushes();
    const std::uint64_t win_start = now_seq - bw;
    if (trend_up) {
      if (last_hi_seq_ + 1 == now_seq && hi_seq_ >= win_start) {
        const Price entering = q[q.size() - 2];
        if (entering >= cached_hi_) {
          cached_hi_ = entering;
          hi_seq_ = now_seq - 1;
        }
      } else {
        const auto prior = q.span_last(bw + 1).first(bw);
        cached_hi_ = 0;
        for (std::size_t idx = 0; idx < bw; ++idx) {
          if (prior[idx] >= cached_hi_) {
            cached_hi_ = prior[idx];
            hi_seq_ = win_start + idx;
          }
        }
      }
      last_hi_seq_ = now_seq;
      if (mark_i <= cached_hi_) return std::nullopt;
    } else {
      if (last_lo_seq_ + 1 == now_seq && lo_seq_ >= win_start) {
        const Price entering = q[q.size() - 2];
        if (entering <= cached_lo_) {
          cached_lo_ = entering;
          lo_seq_ = now_seq - 1;
        }
      } else {
        const auto prior = q.span_last(bw + 1).first(bw);
        cached_lo_ = std::numeric_limits<Price>::max();
        for (std::size_t idx = 0; idx < bw; ++idx) {
          if (prior[idx] <= cached_lo_) {
            cached_lo_ = prior[idx];
            lo_seq_ = win_start + idx;
          }
        }
      }
      last_lo_seq_ = now_seq;
      if (mark_i >= cached_lo_) return std::nullopt;
    }

    const double mark = static_cast<double>(mark_i);
    const double atr = static_cast<double>(abs_sum) / static_cast<double>(params_.atr_window);
    const double stop_dist = atr * (params_.atr_stop_x * 0.01);
    const double tp_dist = stop_dist * (params_.tp_to_stop_x * 0.01);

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
  Price cached_hi_{0};
  Price cached_lo_{std::numeric_limits<Price>::max()};
  std::uint64_t hi_seq_{0};
  std::uint64_t lo_seq_{0};
  std::uint64_t last_hi_seq_{0};
  std::uint64_t last_lo_seq_{0};
};

}  // namespace

std::unique_ptr<Strategy> make_momentum() { return std::make_unique<Momentum>(); }

}  // namespace quicktrade::strategy
