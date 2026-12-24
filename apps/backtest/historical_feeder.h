#pragma once

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "quicktrade/schemas/v1.h"

namespace quicktrade::backtest {

class HistoricalFeeder {
 public:
  bool load(const std::string& csv_path);

  std::size_t size() const noexcept { return ticks_.size(); }
  std::span<const schemas::v1::TickV1> ticks() const noexcept { return ticks_; }

 private:
  std::vector<schemas::v1::TickV1> ticks_;
};

}  // namespace quicktrade::backtest
