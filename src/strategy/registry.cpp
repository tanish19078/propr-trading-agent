#include "propr/strategy/strategy.h"

#include "propr/log/logger.h"

namespace propr::strategy {

namespace {

std::string_view normalize_strategy_name(std::string_view raw) {
  const auto slash = raw.find_last_of("/\\");
  if (slash != std::string_view::npos) raw.remove_prefix(slash + 1);
  for (std::string_view ext : {".dll", ".so", ".dylib"}) {
    if (raw.size() > ext.size() &&
        raw.substr(raw.size() - ext.size()) == ext) {
      raw.remove_suffix(ext.size());
      break;
    }
  }
  if (raw.size() > 3 && raw.substr(0, 3) == "lib") {
    raw.remove_prefix(3);
  }
  return raw;
}

}  // namespace

std::unique_ptr<Strategy> load_strategy(std::string_view name_or_path,
                                        const std::string& params_path) {
  const std::string_view key = normalize_strategy_name(name_or_path);
  std::unique_ptr<Strategy> s;
  if (key == "range_mr") {
    s = make_range_mr();
  } else if (key == "momentum") {
    s = make_momentum();
  } else if (key == "donchian" || key == "donchian_breakout") {
    s = make_donchian();
  } else if (key == "ma_cross") {
    s = make_ma_cross();
  } else if (key == "adaptive") {
    s = make_adaptive();
  } else {
    PROPR_LOG_ERROR("unknown strategy: {}", name_or_path);
    return nullptr;
  }

  if (!params_path.empty() && !s->on_init(params_path)) {
    PROPR_LOG_ERROR("strategy init failed: {} (params={})", s->name(), params_path);
    return nullptr;
  }
  return s;
}

}  // namespace propr::strategy
