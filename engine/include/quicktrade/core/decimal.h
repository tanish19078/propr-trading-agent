#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "quicktrade/core/result.h"
#include "quicktrade/core/types.h"

namespace quicktrade::core {

// Exact fixed-point decimal parsers (no binary floating-point rounding).
Result<Money> parse_money_micro(std::string_view s);
Result<Price> parse_price_micro(std::string_view s);
Result<Qty> parse_qty_nano(std::string_view s);

// Exact fixed-point decimal formatters (trims trailing fractional zeros, e.g. "0.001").
// Ready for any external exchange REST/WS wire adapter.
std::string format_money_micro(Money v);
std::string format_price_micro(Price v);
std::string format_qty_nano(Qty v);

}  // namespace quicktrade::core
