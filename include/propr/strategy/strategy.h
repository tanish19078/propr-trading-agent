#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "propr/schemas/v1.h"
#include "propr/strategy/market_snapshot.h"

namespace propr::strategy {

// Strategy interface. Built-in strategies compile directly into propr_core so calls
// benefit from LTO/inlining with zero dlopen/DLL overhead. Strategies emit IntentV1
// values only — never orders.
class Strategy {
 public:
  virtual ~Strategy() = default;

  virtual const char* name() const = 0;
  virtual bool on_init(const std::string& params_path) = 0;
  virtual std::optional<schemas::v1::IntentV1> on_market(const MarketSnapshot& snap) = 0;
  virtual void on_fill(const schemas::v1::FillV1& /*fill*/) {}
  virtual void on_position(const schemas::v1::PositionUpdateV1& /*pos*/) {}
  virtual void on_shutdown() {}
};

// Built-in strategy factories.
std::unique_ptr<Strategy> make_range_mr();
std::unique_ptr<Strategy> make_momentum();
std::unique_ptr<Strategy> make_donchian();
std::unique_ptr<Strategy> make_ma_cross();
std::unique_ptr<Strategy> make_adaptive();

// Create and initialize a built-in strategy by name ("range_mr", "momentum",
// "donchian" / "donchian_breakout", "ma_cross", "adaptive") or legacy plugin path
// (e.g. "build/strategies/range_mr/range_mr.so"). Returns nullptr on unknown name
// or failed on_init(params_path).
std::unique_ptr<Strategy> load_strategy(std::string_view name_or_path,
                                        const std::string& params_path);

}  // namespace propr::strategy
