#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "quicktrade/schemas/v1.h"
#include "quicktrade/strategy/market_snapshot.h"

namespace quicktrade::strategy {

// Strategy interface. Built-in strategies compile directly into quicktrade_core so calls
// benefit from LTO/inlining with zero dlopen/DLL overhead. Strategies emit IntentV1
// values only — never orders.
class Strategy {
 public:
  virtual ~Strategy() = default;

  virtual const char* name() const = 0;
  virtual bool on_init(const std::string& params_path) = 0;
  virtual void set_asset_base(std::string_view /*asset*/) {}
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

// Create and initialize a built-in strategy by name ("adaptive", "momentum",
// "donchian" / "donchian_breakout", "range_mr", "ma_cross"). Optional `asset_override`
// retargets the strategy to trade a specific symbol in multi-asset portfolios.
std::unique_ptr<Strategy> load_strategy(std::string_view name,
                                        const std::string& params_path,
                                        std::string_view asset_override = {});

}  // namespace quicktrade::strategy
