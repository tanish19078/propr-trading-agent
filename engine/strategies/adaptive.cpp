// adaptive - Kaufman Efficiency Ratio regime router composing momentum (trend)
// and range_mr (mean-reversion), staying flat in the choppy transition dead zone.

#include <yaml-cpp/yaml.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "quicktrade/strategy/strategy.h"

namespace quicktrade::strategy {

namespace {

using core::Qty;
using schemas::v1::FillV1;
using schemas::v1::IntentV1;
using schemas::v1::PositionUpdateV1;

struct Params {
  std::string asset_base{"BTC"};
  int er_window{200};
  int trend_er_bps{1600};  // ER >= 0.16 -> trend (momentum)
  int range_er_bps{1100};  // ER <= 0.11 -> mean-reversion (range_mr)
  Qty quantity_nano{0};    // >0 overrides child quantity_nano; 0 inherits child param
  std::string momentum_params{"momentum.yaml"};
  std::string range_mr_params{"range_mr.yaml"};
};

std::string resolve_child_params(const std::string& parent_path,
                                 const std::string& child_path) {
  namespace fs = std::filesystem;
  const fs::path child{child_path};
  if (child.is_absolute() || fs::exists(child)) return child_path;
  const fs::path rel = fs::path{parent_path}.parent_path() / child;
  if (fs::exists(rel)) return rel.string();
  return child_path;
}

class Adaptive final : public Strategy {
 public:
  Adaptive() : trend_(make_momentum()), range_(make_range_mr()) {}

  const char* name() const override { return "adaptive"; }

  void set_asset_base(std::string_view asset) override {
    params_.asset_base = std::string(asset);
    if (trend_) trend_->set_asset_base(asset);
    if (range_) range_->set_asset_base(asset);
  }

  bool on_init(const std::string& params_path) override {
    try {
      auto y = YAML::LoadFile(params_path);
      params_.asset_base = y["asset_base"].as<std::string>(params_.asset_base);
      params_.er_window = y["er_window"].as<int>(params_.er_window);
      params_.trend_er_bps = y["trend_er_bps"].as<int>(params_.trend_er_bps);
      params_.range_er_bps = y["range_er_bps"].as<int>(params_.range_er_bps);
      if (y["quantity_nano"]) {
        params_.quantity_nano = static_cast<Qty>(y["quantity_nano"].as<long long>(0));
      }
      params_.momentum_params =
          y["momentum_params"].as<std::string>(params_.momentum_params);
      params_.range_mr_params =
          y["range_mr_params"].as<std::string>(params_.range_mr_params);
    } catch (const std::exception&) {
      return false;
    }

    if (params_.er_window <= 0 || params_.range_er_bps < 0 ||
        params_.trend_er_bps < params_.range_er_bps) {
      return false;
    }

    trend_ = make_momentum();
    range_ = make_range_mr();
    const std::string mom_path = resolve_child_params(params_path, params_.momentum_params);
    const std::string rng_path = resolve_child_params(params_path, params_.range_mr_params);
    if (!trend_->on_init(mom_path) || !range_->on_init(rng_path)) return false;
    trend_->set_asset_base(params_.asset_base);
    range_->set_asset_base(params_.asset_base);
    return true;
  }

  std::optional<IntentV1> on_market(const MarketSnapshot& snap) override {
    if (!trend_ || !range_) return std::nullopt;
    const auto* st = snap.find_asset(params_.asset_base);
    if (!st) return std::nullopt;
    const auto& q = st->recent_marks;
    const auto w = static_cast<std::size_t>(params_.er_window);
    if (q.size() <= w) return std::nullopt;

    std::optional<IntentV1> out;
    if (q.efficiency_at_least(w, params_.trend_er_bps)) {
      out = trend_->on_market(snap);
    } else if (q.efficiency_at_most(w, params_.range_er_bps)) {
      out = range_->on_market(snap);
    } else {
      return std::nullopt;  // choppy transition dead zone
    }

    if (out) {
      out->strategy_name = name();
      if (params_.quantity_nano > 0) {
        out->quantity_nano = params_.quantity_nano;
      }
    }
    return out;
  }

  void on_fill(const FillV1& fill) override {
    if (trend_) trend_->on_fill(fill);
    if (range_) range_->on_fill(fill);
  }

  void on_position(const PositionUpdateV1& pos) override {
    if (trend_) trend_->on_position(pos);
    if (range_) range_->on_position(pos);
  }

  void on_shutdown() override {
    if (trend_) trend_->on_shutdown();
    if (range_) range_->on_shutdown();
  }

 private:
  Params params_;
  std::unique_ptr<Strategy> trend_;
  std::unique_ptr<Strategy> range_;
};

}  // namespace

std::unique_ptr<Strategy> make_adaptive() { return std::make_unique<Adaptive>(); }

}  // namespace quicktrade::strategy
