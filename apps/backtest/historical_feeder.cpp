#include "historical_feeder.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <string_view>

namespace quicktrade::backtest {

bool HistoricalFeeder::load(const std::string& csv_path) {
  std::ifstream f(csv_path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) return false;
  const auto len = f.tellg();
  if (len <= 0) return false;
  std::string buf(static_cast<std::size_t>(len), '\0');
  f.seekg(0);
  f.read(buf.data(), len);

  ticks_.clear();
  ticks_.reserve(static_cast<std::size_t>(len) / 28);

  const char* p = buf.data();
  const char* const end = p + buf.size();

  // Skip header line.
  while (p < end && *p != '\n') ++p;
  if (p < end) ++p;

  while (p < end) {
    while (p < end && (*p == '\r' || *p == '\n' || *p == ' ')) ++p;
    if (p >= end) break;

    const char* line_end = p;
    while (line_end < end && *line_end != '\n') ++line_end;
    const char* r_end = (line_end > p && *(line_end - 1) == '\r') ? (line_end - 1) : line_end;

    const char* c1 = p;
    while (c1 < r_end && *c1 != ',') ++c1;
    const char* c2 = (c1 < r_end) ? (c1 + 1) : r_end;
    while (c2 < r_end && *c2 != ',') ++c2;

    if (c1 < r_end && c2 < r_end) {
      core::Nanos ts = 0;
      core::Price px = 0;
      auto [e1, ec1] = std::from_chars(p, c1, ts);
      auto [e2, ec2] = std::from_chars(c2 + 1, r_end, px);
      if (ec1 == std::errc{} && ec2 == std::errc{} && e1 == c1 && e2 == r_end) {
        schemas::v1::TickV1 t;
        t.at_ns = ts;
        t.base.assign(c1 + 1, static_cast<std::size_t>(c2 - (c1 + 1)));
        t.mark_micro = px;
        t.bid_micro = px;
        t.ask_micro = px;
        ticks_.push_back(std::move(t));
      }
    }
    p = (line_end < end) ? (line_end + 1) : end;
  }

  if (!std::is_sorted(ticks_.begin(), ticks_.end(),
                      [](const auto& a, const auto& b) { return a.at_ns < b.at_ns; })) {
    std::sort(ticks_.begin(), ticks_.end(),
              [](const auto& a, const auto& b) { return a.at_ns < b.at_ns; });
  }
  return !ticks_.empty();
}

}  // namespace quicktrade::backtest
