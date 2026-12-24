#include "quicktrade/strategy/strategy.h"

#include "quicktrade/log/logger.h"

namespace quicktrade::strategy {

std::unique_ptr<Strategy> load_strategy(std::string_view name,
                                        const std::string& params_path,
                                        std::string_view asset_override) {
  std::unique_ptr<Strategy> s;
  if (name == "adaptive") {
    s = make_adaptive();
  } else if (name == "momentum") {
    s = make_momentum();
  } else if (name == "donchian" || name == "donchian_breakout") {
    s = make_donchian();
  } else if (name == "range_mr") {
    s = make_range_mr();
  } else if (name == "ma_cross") {
    s = make_ma_cross();
  } else {
    QUICKTRADE_LOG_ERROR("unknown strategy: {}", name);
    return nullptr;
  }

  if (!params_path.empty() && !s->on_init(params_path)) {
    QUICKTRADE_LOG_ERROR("strategy init failed: {} (params={})", s->name(), params_path);
    return nullptr;
  }
  if (!asset_override.empty()) {
    s->set_asset_base(asset_override);
  }
  return s;
}

}  // namespace quicktrade::strategy
