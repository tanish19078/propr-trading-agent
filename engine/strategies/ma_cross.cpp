// ma_cross - O(1) prefix-sum fast/slow SMA crossover baseline strategy.

#include <yaml-cpp/yaml.h>

#include <algorithm>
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
  int fast_ma{50};
  int slow_ma{200};
  int stop_bps{50};
  int tp_to_stop_x{150};
  int min_efficiency_bps{0};
  Qty quantity_nano{0};  // 0 = delegate full headroom sizing to RiskEngine
  int cooldown_ticks{30};
};

class MaCross final : public Strategy {
 public:
  const char* name() const override { return "ma_cross"; }
  void set_asset_base(std::string_view asset) override { params_.asset_base = std::string(asset); }

  bool on_init(const std::string& params_path) override {
    try {
      auto y = YAML::LoadFile(params_path);
      params_.asset_base = y["asset_base"].as<std::string>(params_.asset_base);
      params_.fast_ma = y["fast_ma"].as<int>(params_.fast_ma);
      params_.slow_ma = y["slow_ma"].as<int>(params_.slow_ma);
      params_.stop_bps = y["stop_bps"].as<int>(params_.stop_bps);
      params_.tp_to_stop_x = y["tp_to_stop_x"].as<int>(params_.tp_to_stop_x);
      if (y["min_efficiency_bps"]) {
        params_.min_efficiency_bps = y["min_efficiency_bps"].as<int>();
      }
      params_.quantity_nano =
          static_cast<Qty>(y["quantity_nano"].as<long long>(params_.quantity_nano));
      params_.cooldown_ticks = y["cooldown_ticks"].as<int>(params_.cooldown_ticks);
    } catch (const std::exception&) {
      return false;
    }
    return params_.fast_ma > 0 && params_.fast_ma < params_.slow_ma;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    ++ticks_since_last_entry_;
    const auto* st = snap.find_asset(params_.asset_base);
    if (!st) return std::nullopt;
    const auto& q = st->recent_marks;
    const auto slow_n = static_cast<std::size_t>(params_.slow_ma);
    if (q.size() < slow_n) return std::nullopt;

    // O(1) exact cross-multiply of cumulative prefix sums.
    const auto fast_n = static_cast<std::size_t>(params_.fast_ma);
    const __int128 lhs =
        static_cast<__int128>(q.sum_last(fast_n)) * static_cast<__int128>(slow_n);
    const __int128 rhs =
        static_cast<__int128>(q.sum_last(slow_n)) * static_cast<__int128>(fast_n);
    const int sign = lhs > rhs ? 1 : (lhs < rhs ? -1 : 0);

    const int prev = prev_sign_;
    prev_sign_ = sign;
    if (prev == 0 || sign == 0 || sign == prev) return std::nullopt;
    if (ticks_since_last_entry_ < params_.cooldown_ticks) return std::nullopt;

    if (params_.min_efficiency_bps > 0 && q.size() > slow_n &&
        !q.efficiency_at_least(slow_n, params_.min_efficiency_bps)) {
      return std::nullopt;
    }

    ticks_since_last_entry_ = 0;
    return make_intent_(snap.at_ns, sign > 0, static_cast<double>(st->mark));
  }

 private:
  IntentV1 make_intent_(core::Nanos at_ns, bool is_long, double mark) const {
    IntentV1 i;
    i.strategy_name = name();
    i.kind = is_long ? IntentKindV1::OpenLong : IntentKindV1::OpenShort;
    i.asset_base = params_.asset_base;
    i.quantity_nano = params_.quantity_nano;
    i.suggested_entry_price_micro = static_cast<Price>(mark);

    const double stop_dist = mark * (params_.stop_bps * 0.0001);
    const double tp_dist = stop_dist * (params_.tp_to_stop_x * 0.01);
    const double stop = is_long ? mark - stop_dist : mark + stop_dist;
    const double tp = is_long ? mark + tp_dist : mark - tp_dist;
    i.stop_loss_price_micro = static_cast<Price>(std::max(stop, 1.0));
    i.take_profit_price_micro = static_cast<Price>(std::max(tp, 1.0));
    i.emitted_at_ns = at_ns;
    return i;
  }

  Params params_;
  int prev_sign_{0};
  int ticks_since_last_entry_{1 << 20};
};

}  // namespace

std::unique_ptr<Strategy> make_ma_cross() { return std::make_unique<MaCross>(); }

}  // namespace quicktrade::strategy
